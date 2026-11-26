#include "abatement_poller.h"

#include <algorithm>

namespace abatement {

using std::chrono::steady_clock;

PollerConfig
makePollerConfig(const config::AbatementSettings& settings)
{
    PollerConfig pollerConfig;
    pollerConfig.connection.host = settings.host;
    pollerConfig.connection.port = settings.port;
    pollerConfig.connection.connectTimeout = settings.connectTimeout;
    pollerConfig.connection.requestTimeout = settings.requestTimeout;
    pollerConfig.unit = settings.unit;
    pollerConfig.pollPeriod = settings.pollPeriod;
    pollerConfig.reconnectMin = settings.reconnectMin;
    pollerConfig.reconnectMax = settings.reconnectMax;
    pollerConfig.frozenAfter = settings.frozenAfter;
    return pollerConfig;
}

Poller::Poller(asio::any_io_executor executor, const config::AbatementSettings& settings, logging::Logger log)
    : Poller(std::move(executor), makePollerConfig(settings), std::move(log))
{}

Poller::Poller(asio::any_io_executor executor, PollerConfig config, logging::Logger log)
    : executor_(executor)
    , config_(std::move(config))
    , log_(std::move(log))
    , client_(executor, config_.connection)
{}

asio::awaitable<void>
Poller::wait(std::chrono::milliseconds duration)
{
    asio::steady_timer timer(executor_, duration);
    co_await timer.async_wait(asio::use_awaitable);
}

asio::awaitable<void>
Poller::run()
{
    auto backoff = config_.reconnectMin;
    auto nextPoll = steady_clock::now();

    for (;;) {
        if (!client_.connected()) {
            auto connected = co_await client_.connect();
            if (!connected) {
                onError(connected.error());
                co_await wait(backoff);
                backoff = std::min(backoff * 2, config_.reconnectMax);
                continue;
            }
            backoff = config_.reconnectMin;
            // during an outage every retry connects before it fails again: keep that out of the info log
            log_.log(errorReported_ ? logging::Level::Debug : logging::Level::Info,
                     "connected to {}:{}",
                     config_.connection.host,
                     config_.connection.port);
            last_.reset();  // after a reconnect, report the first status in full
            nextPoll = steady_clock::now();
        }

        auto registers = co_await client_.readInputRegisters(config_.unit, StatusAddress, StatusSize);
        if (registers) {
            auto status = decodeStatus(registers.value());
            if (status) {
                if (errorReported_) {
                    log_.info("link restored after {} failed attempt(s)", failedAttempts_);
                }
                errorReported_ = false;
                failedAttempts_ = 0;
                onStatus(status.value(), steady_clock::now());
            } else {
                onError(status.error());
            }
        } else {
            onError(registers.error());
        }

        // fixed-rate schedule: a slow reply shortens the next wait instead of shifting every later poll
        nextPoll += config_.pollPeriod;
        const auto now = steady_clock::now();
        if (nextPoll < now) {
            nextPoll = now;  // fell behind (for example after a timeout): do not fire a burst of catch-up polls
        }
        asio::steady_timer timer(executor_, nextPoll);
        co_await timer.async_wait(asio::use_awaitable);
    }
}

void
Poller::onStatus(const Status& status, steady_clock::time_point now)
{
    const bool first = !last_.has_value();
    const bool changed = first || status.state != last_->state || status.target != last_->target
                         || status.controlOwner != last_->controlOwner || status.ready != last_->ready
                         || status.watchdogTripped != last_->watchdogTripped || status.scanOverrun != last_->scanOverrun
                         || status.faultCode != last_->faultCode;

    if (first || status.scanCounter != last_->scanCounter) {
        scanChangedAt_ = now;
        if (frozenReported_) {
            log_.info("scan_counter is changing again: controller is running");
            frozenReported_ = false;
        }
    } else if (!frozenReported_ && now - scanChangedAt_ >= config_.frozenAfter) {
        // Modbus answers, but the controller does not scan: only the scan counter reveals it (§6)
        log_.warning("scan_counter stuck at {} for {} ms: device controller frozen?",
                     status.scanCounter,
                     std::chrono::duration_cast<std::chrono::milliseconds>(now - scanChangedAt_).count());
        frozenReported_ = true;
    }

    if (changed) {
        if (status.uptimeS < (last_ ? last_->uptimeS : 0)) {
            log_.warning("uptime went backwards: the unit restarted, its totalizers were reset");
        }
        log_.info("status: {}", summary(status));
        lastReport_ = now;
    } else if (now - lastReport_ >= config_.reportEvery) {
        log_.info("status: {}", summary(status));
        lastReport_ = now;
    }
    last_ = status;
}

void
Poller::onError(const modbus::Error& error)
{
    ++failedAttempts_;
    if (!errorReported_) {
        log_.warning("{}", modbus::describe(error));
        errorReported_ = true;  // a streak is logged once; the first good status ends it
    }
}

}  // namespace abatement
