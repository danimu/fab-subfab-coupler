#include "abatement_poller.h"

namespace coupler::abatement {

using std::chrono::steady_clock;

namespace {

modbus::ClientConfig
makeClientConfig(const config::AbatementSettings& settings)
{
    modbus::ClientConfig clientConfig;
    clientConfig.host = settings.host;
    clientConfig.port = settings.port;
    clientConfig.connectTimeout = settings.timeout;
    clientConfig.requestTimeout = settings.timeout;
    return clientConfig;
}

}  // namespace

Poller::Poller(asio::any_io_executor executor, const config::AbatementSettings& settings, logging::Logger log)
    : executor_(executor)
    , settings_(settings)
    , log_(std::move(log))
    , client_(executor, makeClientConfig(settings))
{}

asio::awaitable<void>
Poller::wait(std::chrono::milliseconds duration)
{
    asio::steady_timer timer(executor_, duration);
    co_await timer.async_wait(asio::use_awaitable);
}

void
Poller::setControlCycle(ControlCycle cycle,
                        std::function<void(const WriteAction& action, WriteFailure, core::SteadyTime)> onWriteError,
                        std::function<void()> onReadError,
                        std::function<void()> onLinkOk)
{
    controlCycle_ = std::move(cycle);
    onWriteError_ = std::move(onWriteError);
    onReadError_ = std::move(onReadError);
    onLinkOk_ = std::move(onLinkOk);
}

asio::awaitable<bool>
Poller::releaseClaim()
{
    if (!client_.connected()) {
        co_return true;
    }
    auto written = co_await client_.writeSingleRegister(settings_.unit, ControlClaimAddress, 0);
    if (written) {
        log_.info("control released: claim = 0");
        co_return true;
    }
    log_.warning("releasing control failed: {}", modbus::describe(written.error()));
    co_return false;
}

asio::awaitable<void>
Poller::execute(const WriteAction& action)
{
    if (stopping_) {
        co_return;
    }
    auto written = co_await client_.writeSingleRegister(settings_.unit, action.address(), action.value);
    if (written) {
        log_.debug("wrote {}", describe(action));
    } else {
        const auto failure =
            written.error().kind == modbus::ErrorClass::Protocol ? WriteFailure::Refused : WriteFailure::Transport;
        const bool expected = (failure == WriteFailure::Refused) && (action.kind == WriteAction::Kind::Claim);
        log_.log(expected ? logging::Level::Debug : logging::Level::Warning,
                 "write {} failed: {}",
                 describe(action),
                 modbus::describe(written.error()));
        if (onWriteError_) {
            onWriteError_(action, failure, steady_clock::now());
        }
    }
}

asio::awaitable<void>
Poller::run()
{
    auto nextPoll = steady_clock::now();

    while (!stopping_) {
        if (!client_.connected()) {
            auto connected = co_await client_.connect();
            if (!connected) {
                onError(connected.error());
                co_await wait(settings_.reconnect);
                continue;
            }
            // During an outage every retry connects before it fails again.
            log_.log(errorReported_ ? logging::Level::Debug : logging::Level::Info,
                     "connected to {}:{}",
                     settings_.host,
                     settings_.port);
            lastStatus_.reset();
            nextPoll = steady_clock::now();
        }

        auto registers = co_await client_.readInputRegisters(settings_.unit, StatusAddress, StatusSize);
        if (registers) {
            auto status = decodeStatus(registers.value());
            if (status) {
                if (errorReported_) {
                    log_.info("link restored after {} failed attempt(s)", failedAttempts_);
                }
                errorReported_ = false;
                failedAttempts_ = 0;
                onStatus(status.value(), steady_clock::now());
                if (controlCycle_ && !stopping_) {
                    for (const auto& action : controlCycle_(status.value(), steady_clock::now())) {
                        co_await execute(action);
                    }
                }
            } else {
                onError(status.error());
            }
        } else {
            onError(registers.error());
        }

        if (!errorReported_ && onLinkOk_) {
            onLinkOk_();
        }

        // Fixed-rate schedule: a slow reply shortens the next wait instead of shifting every later poll.
        nextPoll += settings_.pollPeriod;
        const auto now = steady_clock::now();
        if (nextPoll < now) {
            nextPoll = now;  // no burst of catch-up polls after a timeout
        }
        asio::steady_timer timer(executor_, nextPoll);
        co_await timer.async_wait(asio::use_awaitable);
    }
}

void
Poller::onStatus(const Status& status, steady_clock::time_point now)
{
    const bool isFirstStatus = !lastStatus_.has_value();
    const bool statusChanged =
        isFirstStatus || status.state != lastStatus_->state || status.target != lastStatus_->target
        || status.controlOwner != lastStatus_->controlOwner || status.ready != lastStatus_->ready
        || status.watchdogTripped != lastStatus_->watchdogTripped || status.scanOverrun != lastStatus_->scanOverrun
        || status.faultCode != lastStatus_->faultCode;

    if (statusChanged) {
        if (status.uptimeS < (lastStatus_ ? lastStatus_->uptimeS : 0)) {
            log_.warning("uptime went backwards: the unit restarted, its totalizers were reset");
        }
        log_.info("status: {}", summary(status));
        lastReportAt_ = now;
    } else if (now - lastReportAt_ >= ReportEvery) {
        log_.info("status: {}", summary(status));
        lastReportAt_ = now;
    }
    lastStatus_ = status;
}

void
Poller::onError(const modbus::Error& error)
{
    ++failedAttempts_;
    if (!errorReported_) {
        log_.warning("{}", modbus::describe(error));
        errorReported_ = true;
    }
    if (onReadError_) {
        onReadError_();
    }
}

}  // namespace coupler::abatement
