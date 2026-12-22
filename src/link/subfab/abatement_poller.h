// Without a control cycle the poller never writes. Control and polling share this loop because the
// Modbus client handles one request at a time. Runs on the coupler's io_context thread.
#pragma once

#include "abatement_status.h"
#include "device_controller.h"
#include "logging/logger.h"
#include "modbus_client.h"
#include "settings.h"

#include <asio.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

namespace coupler::abatement {

using ControlCycle = std::function<std::vector<WriteAction>(const Status&, core::SteadyTime now)>;

class Poller
{
public:
    Poller(asio::any_io_executor executor, const config::AbatementSettings& settings, logging::Logger log);

    asio::awaitable<void> run();

    void setControlCycle(ControlCycle cycle,
                         std::function<void(const WriteAction&, WriteFailure, core::SteadyTime)> onWriteError,
                         std::function<void()> onReadError,
                         std::function<void()> onLinkOk);

    void stop() { stopping_ = true; }

    // Best effort: a request of the still-running cycle may collide. Call after `stop()`.
    asio::awaitable<bool> releaseClaim();

private:
    asio::awaitable<void> wait(std::chrono::milliseconds duration);
    asio::awaitable<void> execute(const WriteAction& action);
    void onStatus(const Status& status, std::chrono::steady_clock::time_point now);
    void onError(const modbus::Error& error);

    asio::any_io_executor executor_;
    static constexpr std::chrono::seconds ReportEvery{5};

    config::AbatementSettings settings_;
    logging::Logger log_;
    modbus::Client client_;
    ControlCycle controlCycle_;
    std::function<void(const WriteAction&, WriteFailure, core::SteadyTime)> onWriteError_;
    std::function<void()> onReadError_;
    std::function<void()> onLinkOk_;

    std::optional<Status> lastStatus_;
    std::chrono::steady_clock::time_point lastReportAt_;
    bool stopping_ = false;
    bool errorReported_ = false;   // only the first failure of a streak is logged
    unsigned failedAttempts_ = 0;  // since the last good status
};

}  // namespace coupler::abatement
