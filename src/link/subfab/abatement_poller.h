// abatement_poller.h - read-only poll loop for the abatement unit (observe stage).
//
// Connects to the unit's Modbus server (reconnecting with backoff), reads the 28-register status
// block every poll period on a fixed-rate schedule, decodes it and logs what changes.
// It never writes. Runs on the coupler's io_context thread.
#pragma once

#include "abatement_status.h"
#include "logging/logger.h"
#include "modbus_client.h"
#include "settings.h"

#include <asio.hpp>

#include <chrono>
#include <cstdint>
#include <optional>

namespace abatement {

struct PollerConfig
{
    modbus::ClientConfig connection;
    std::uint8_t unit = 1;
    std::chrono::milliseconds pollPeriod{200};
    std::chrono::milliseconds reconnectMin{500};
    std::chrono::milliseconds reconnectMax{4000};
    std::chrono::milliseconds frozenAfter{1000};  ///< scan_counter unchanged this long: controller frozen
    std::chrono::seconds reportEvery{5};          ///< periodic status line while nothing changes
};

/// Translates the settings; the poller's own tunables that are not configurable keep their defaults.
PollerConfig
makePollerConfig(const config::AbatementSettings& settings);

class Poller
{
public:
    Poller(asio::any_io_executor executor, PollerConfig config, logging::Logger log);
    Poller(asio::any_io_executor executor, const config::AbatementSettings& settings, logging::Logger log);

    /// Runs until cancelled (the surrounding coroutine is cancelled on shutdown).
    asio::awaitable<void> run();

    const std::optional<Status>& lastStatus() const noexcept { return last_; }

private:
    asio::awaitable<void> wait(std::chrono::milliseconds duration);
    void onStatus(const Status& status, std::chrono::steady_clock::time_point now);
    void onError(const modbus::Error& error);

    asio::any_io_executor executor_;
    PollerConfig config_;
    logging::Logger log_;
    modbus::Client client_;

    std::optional<Status> last_;
    std::chrono::steady_clock::time_point scanChangedAt_;
    std::chrono::steady_clock::time_point lastReport_;
    bool frozenReported_ = false;
    bool errorReported_ = false;   ///< log the first failure of a streak only
    unsigned failedAttempts_ = 0;  ///< failures since the last good status
};

}  // namespace abatement
