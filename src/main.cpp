#include "abatement_poller.h"
#include "decision.h"
#include "device_controller.h"
#include "eda_client.h"
#include "forecast.h"
#include "idle_hint.h"
#include "loader.h"
#include "logging/backend.h"
#include "logging/logger.h"
#include "savings.h"
#include "tool_feed.h"
#include "tool_state.h"

#include <fmt/format.h>
#include <asio.hpp>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>

namespace coupler {

using namespace core;  // the pure logic types are used unqualified throughout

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

asio::awaitable<bool>
releaseOnShutdown(abatement::Poller& poller, logging::Logger& logger)
{
    logger.info("releasing control, up to about 10 s if the unit is unreachable");
    poller.stop();
    bool released = co_await poller.releaseClaim();
    for (int attempt = 1; !released && attempt < 10; ++attempt) {
        asio::steady_timer pause(co_await asio::this_coro::executor, std::chrono::milliseconds(50));
        co_await pause.async_wait(asio::use_awaitable);
        released = co_await poller.releaseClaim();
    }
    co_return released;
}

// The only place that reads the clock for the store, which stays pure. `hintTracker` may be null.
class ToolStateListener final : public ToolFeedListener
{
public:
    ToolStateListener(ToolStateStore& toolStateStore,
                      IdleHintTracker* hintTracker,
                      logging::Logger log,
                      std::function<void()> onChange)
        : toolStateStore_(toolStateStore)
        , hintTracker_(hintTracker)
        , log_(std::move(log))
        , onChange_(std::move(onChange))
    {}

    void onToolEvent(const ToolEvent& event) override
    {
        log_.info("{}", describe(event));
        if (hintTracker_ && event.kind == ToolEventKind::IdleExpected) {
            hintTracker_->onHint(std::chrono::milliseconds(event.expectedIdleMs), now());
        }
        if (const auto anomaly = toolStateStore_.apply(event, now())) {
            log_.warning("tool state anomaly: {}", describe(*anomaly));
        }
        notifyChange();
    }
    void onChamberEvent(const ChamberEvent& event) override
    {
        log_.info("{}", describe(event));
        if (hintTracker_ && event.kind == ChamberEventKind::ExecutionStarted) {
            if (const auto verdict = hintTracker_->onWorkStarted(now())) {
                logVerdict(*verdict);
            }
        }
        if (const auto anomaly = toolStateStore_.apply(event, now())) {
            log_.warning("tool state anomaly: {}", describe(*anomaly));
        }
        notifyChange();
    }
    void onSnapshot(const ToolSnapshot& snapshot) override
    {
        log_.info("{}", describe(snapshot));
        toolStateStore_.apply(snapshot, now());
        notifyChange();
    }
    void onStatus(Feed feed, FeedStatus status, const std::string& detail) override
    {
        const auto level = status == FeedStatus::Down ? logging::Level::Warning : logging::Level::Info;
        log_.log(level, "[{}] feed {}{}{}", name(feed), name(status), detail.empty() ? "" : ": ", detail);
        if (hintTracker_ && feed == Feed::Eda && status == FeedStatus::Down) {
            hintTracker_->onFeedLost();
        }
        toolStateStore_.setFeedStatus(feed, status, now());
        notifyChange();
    }

private:
    static SteadyTime now() { return std::chrono::steady_clock::now(); }
    void logVerdict(const HintVerdict& verdict) const
    {
        const auto toSeconds = [](std::chrono::milliseconds duration) {
            return std::chrono::duration_cast<std::chrono::duration<double>>(duration).count();
        };
        log_.info("idle hint: expected {:.1f} s, real {:.1f} s: {} (clean hints in a row: {})",
                  toSeconds(verdict.expected),
                  toSeconds(verdict.actual),
                  verdict.early ? "EARLY START" : "ok",
                  verdict.cleanStreak);
        if (verdict.trustChanged) {
            log_.log(verdict.trusted ? logging::Level::Info : logging::Level::Warning,
                     "idle hint: {}",
                     verdict.trusted ? "trusted from now on" : "trust lost, back to the lead-time rule");
        }
    }
    void notifyChange() const
    {
        if (onChange_) {
            onChange_();
        }
    }

    ToolStateStore& toolStateStore_;
    IdleHintTracker* hintTracker_;
    logging::Logger log_;
    std::function<void()> onChange_;
};

class ControlCycleRunner
{
public:
    ControlCycleRunner(ToolStateStore& toolStateStore,
                       IdleHintTracker& hintTracker,
                       ForecastEngine forecastEngine,
                       abatement::DeviceController& deviceController,
                       Media fullRates,
                       const DecisionSettings& decisionSettings,
                       logging::Logger log)
        : toolStateStore_(toolStateStore)
        , hintTracker_(hintTracker)
        , forecastEngine_(std::move(forecastEngine))
        , deviceController_(deviceController)
        , savingsMeter_(fullRates)
        , decisionSettings_(decisionSettings)
        , log_(std::move(log))
    {}

    std::vector<abatement::WriteAction> operator()(const abatement::Status& status, SteadyTime now)
    {
        deviceController_.noteStatus(status, now);
        const auto toolView = toolStateStore_.view();
        const auto forecast = forecastEngine_.forecast(hintTracker_.usableGap(now));
        const auto decision = decide(toolView, deviceController_.deviceView(status), forecast, decisionSettings_, now);
        if (decision.level != lastLevel_ || decision.reason != lastReason_) {
            log_.info("decision: {} ({}), gap {:.1f} s from {}",
                      name(decision.level),
                      name(decision.reason),
                      std::chrono::duration_cast<std::chrono::duration<double>>(forecast.gap).count(),
                      name(forecast.source));
            lastLevel_ = decision.level;
            lastReason_ = decision.reason;
        }
        addSavingsSample(status, now);
        return deviceController_.step(status, decision.level, now);
    }

private:
    void addSavingsSample(const abatement::Status& status, SteadyTime now)
    {
        SavingsSample sample;
        switch (status.state) {
            case abatement::State::Sleep1:
                sample.level = Level::Sleep1;
                break;
            case abatement::State::Sleep2:
                sample.level = Level::Sleep2;
                break;
            default:
                sample.level = Level::Full;
                break;
        }
        const DeviceView deviceView = deviceController_.deviceView(status);
        sample.verified = deviceView.controlVerified && !status.inTransition && sample.level != Level::Full;
        sample.uptimeS = status.uptimeS;
        sample.totals = {static_cast<double>(status.fuelTotalSl),
                         static_cast<double>(status.o2TotalSl),
                         static_cast<double>(status.n2TotalSl),
                         static_cast<double>(status.waterTotalL)};

        if (auto finished = savingsMeter_.addSample(sample, now)) {
            log_.info("savings interval: {:.1f} s at {}: {}",
                      std::chrono::duration_cast<std::chrono::duration<double>>(finished->duration).count(),
                      name(finished->level),
                      describe(*finished));
        }
        if (now - lastSavingsReport_ >= SavingsReportEvery) {
            const auto total = savingsMeter_.total();
            log_.info("savings total: {:.1f} s at reduced level: {}",
                      std::chrono::duration_cast<std::chrono::duration<double>>(total.duration).count(),
                      describe(total));
            lastSavingsReport_ = now;
        }
    }

    static constexpr std::chrono::seconds SavingsReportEvery{30};

    ToolStateStore& toolStateStore_;
    IdleHintTracker& hintTracker_;
    ForecastEngine forecastEngine_;
    abatement::DeviceController& deviceController_;
    SavingsMeter savingsMeter_;
    DecisionSettings decisionSettings_;
    logging::Logger log_;
    SteadyTime lastSavingsReport_{};
    Level lastLevel_ = Level::Full;
    Reason lastReason_ = Reason::FeedNotUp;
};

}  // namespace

}  // namespace coupler

using namespace coupler;
using namespace coupler::core;
using namespace coupler::tool;

int
main(int argc, char** argv)
{
    if (argc > 2 || (argc == 2 && argv[1][0] == '-')) {
        fmt::print(stderr, "usage: {} [config.yaml]   (default: config/coupler.yaml)\n", argv[0]);
        return 2;
    }
    // gRPC reads this once, when its first object is created. overwrite = 0 lets the environment win for debugging.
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

    int exitCode = 0;
    asio::io_context ioContext;
    asio::signal_set signals(ioContext, SIGINT, SIGTERM);

    // Declared after the io_context so that they are destroyed before it: the feed's thread is joined
    // while the loop still exists.
    ToolStateStore toolState;
    std::unique_ptr<IdleHintTracker> hintTracker;
    if (settings.abatement && settings.abatement->control) {
        hintTracker = std::make_unique<IdleHintTracker>(settings.abatement->control->idleHint);
    }
    ToolStateListener toolEvents{toolState, hintTracker.get(), logging::Logger(logService, "tool"), {}};
    std::unique_ptr<EdaClient> edaClient;
    if (settings.eda) {
        log.info("EDA feed: {}", settings.eda->target);
        edaClient = std::make_unique<EdaClient>(
            *settings.eda, ioContext.get_executor(), toolEvents, logging::Logger(logService, "eda"));
        edaClient->start();
    }

    std::unique_ptr<abatement::Poller> poller;
    std::unique_ptr<abatement::DeviceController> controller;
    std::unique_ptr<ControlCycleRunner> controlCycle;
    if (settings.abatement) {
        log.info("abatement unit: Modbus {}:{} unit {}, poll {} ms",
                 settings.abatement->host,
                 settings.abatement->port,
                 static_cast<int>(settings.abatement->unit),
                 settings.abatement->pollPeriod.count());
        poller = std::make_unique<abatement::Poller>(
            ioContext.get_executor(), *settings.abatement, logging::Logger(logService, "poller"));
        if (settings.abatement->control) {
            const auto& control = *settings.abatement->control;
            controller = std::make_unique<abatement::DeviceController>(
                abatement::DeviceController::Settings{.clientId = control.clientId,
                                                      .heartbeat = control.heartbeat,
                                                      .verifyTimeout = control.verifyTimeout,
                                                      .frozenAfter = settings.abatement->frozenAfter,
                                                      .claimRetry = control.claimRetry,
                                                      .errorStreakLimit = control.errorStreakLimit},
                logging::Logger(logService, "control"));
            // Lives at main's scope: the poller coroutine keeps calling it after this block ends.
            controlCycle = std::make_unique<ControlCycleRunner>(toolState,
                                                                *hintTracker,
                                                                ForecastEngine(control.forecast),
                                                                *controller,
                                                                control.fullRates,
                                                                control.decision,
                                                                logging::Logger(logService, "control"));
            ControlCycleRunner* runner = controlCycle.get();
            poller->setControlCycle(
                [runner](const abatement::Status& status, SteadyTime now) { return (*runner)(status, now); },
                [deviceController = controller.get()](
                    const abatement::WriteAction& action, abatement::WriteFailure failure, core::SteadyTime time) {
                    deviceController->noteWriteError(action, failure, time);
                },
                [deviceController = controller.get()] { deviceController->noteLinkDown(); },
                [deviceController = controller.get()] { deviceController->noteLinkOk(); });
        }
        asio::co_spawn(ioContext, poller->run(), [&](std::exception_ptr error) {
            if (error) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::exception& exception) {
                    log.error("poller stopped: {}", exception.what());
                } catch (...) {
                    log.error("poller stopped: unknown exception");
                }
                exitCode = 1;
                ioContext.stop();
            }
        });
    }

    signals.async_wait([&](const asio::error_code&, int signal) {
        log.info("signal {} received, shutting down", signal);
        if (!poller) {
            ioContext.stop();
            return;
        }
        asio::co_spawn(ioContext, releaseOnShutdown(*poller, log), [&](const std::exception_ptr& error, bool released) {
            if (error) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::exception& exception) {
                    log.error("shutdown release failed: {}", exception.what());
                } catch (...) {
                    log.error("shutdown release failed: unknown exception");
                }
                exitCode = 1;
            } else if (!released) {
                log.error("control could not be released; the unit's watchdog takes over");
                exitCode = 1;
            }
            ioContext.stop();
        });
    });

    ioContext.run();
    if (edaClient) {
        edaClient->stop();
    }

    ioContext.restart();
    ioContext.poll();  // events already posted must reach the listener before it goes away
    log.info("coupler stopped");

    return exitCode;
}
