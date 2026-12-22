#include "device_controller.h"

#include <fmt/format.h>

#include "abatement_poller.h"

namespace coupler::abatement {

using namespace core;  // the decision types are used unqualified throughout

namespace {

std::optional<Level>
readBackLevel(const Status& status)
{
    switch (status.target) {
        case State::Full:
            return Level::Full;
        case State::Sleep1:
            return Level::Sleep1;
        case State::Sleep2:
            return Level::Sleep2;
        default:
            return std::nullopt;
    }
}

std::uint16_t
modeValue(Level level)
{
    switch (level) {
        case Level::Full:
            return ModeFull;
        case Level::Sleep1:
            return ModeSleep1;
        case Level::Sleep2:
            return ModeSleep2;
    }
    return ModeFull;
}

bool
isOperating(const Status& status)
{
    switch (status.state) {
        case State::Stop:
        case State::Starting:
        case State::Stopping:
        case State::Fault:
            return false;
        default:
            return true;
    }
}

}  // namespace

const char*
name(ControlState state)
{
    switch (state) {
        case ControlState::Disconnected:
            return "DISCONNECTED";
        case ControlState::Claiming:
            return "CLAIMING";
        case ControlState::Controlled:
            return "CONTROLLED";
    }
    return "?";
}

std::uint16_t
WriteAction::address() const noexcept
{
    switch (kind) {
        case Kind::Claim:
            return ControlClaimAddress;
        case Kind::Heartbeat:
            return HeartbeatAddress;
        case Kind::Mode:
            return ModeCommandAddress;
    }
    return 0;
}

std::string
describe(const WriteAction& action)
{
    switch (action.kind) {
        case WriteAction::Kind::Claim:
            return fmt::format("claim={}", action.value);
        case WriteAction::Kind::Heartbeat:
            return fmt::format("heartbeat={}", action.value);
        case WriteAction::Kind::Mode:
            return fmt::format("mode={}", action.value);
    }
    return "?";
}

DeviceController::DeviceController(Settings settings, logging::Logger log)
    : settings_(settings)
    , log_(std::move(log))
{}

void
DeviceController::noteStatus(const Status& status, const SteadyTime now)
{
    if (!scanSeen_ || status.scanCounter != lastScanCounter_) {
        scanSeen_ = true;
        lastScanCounter_ = status.scanCounter;
        scanChangedAt_ = now;
        if (frozen_) {
            frozen_ = false;
            log_.info("unit scans again: scan_counter {} is changing", status.scanCounter);
        }
    } else if (!frozen_ && now - scanChangedAt_ >= settings_.frozenAfter) {
        frozen_ = true;
        log_.warning("scan_counter stuck at {} for {} ms: unit frozen, its status is not trusted",
                     status.scanCounter,
                     std::chrono::duration_cast<std::chrono::milliseconds>(now - scanChangedAt_).count());
    }
}

DeviceView
DeviceController::deviceView(const Status& status) const
{
    return DeviceView{
        .commanded = commandedLevel_,
        .operating = isOperating(status),
        .controlVerified = !frozen_ && status.controlOwner == settings_.clientId && status.controlHeld,
        .healthy = errorStreak_ < settings_.errorStreakLimit,
    };
}

std::vector<WriteAction>
DeviceController::step(const Status& status, const Level requestedLevel, const SteadyTime now)
{
    std::vector<WriteAction> actions;

    if (state_ == ControlState::Disconnected || status.controlOwner != settings_.clientId || !status.controlHeld) {
        if (state_ == ControlState::Controlled) {
            log_.warning("control lost: owner is {}, watchdogTripped={}; claiming again",
                         status.controlOwner,
                         status.watchdogTripped);
        }
        state_ = ControlState::Claiming;
        pending_ = false;
        if (claimRefused_) {
            warnRefusalOnce(status);
            if (now - claimRefusedAt_ < settings_.claimRetry) {
                return actions;
            }
        }
        actions.push_back({WriteAction::Kind::Claim, settings_.clientId});
        return actions;
    }

    if (state_ != ControlState::Controlled) {
        state_ = ControlState::Controlled;
        lastHeartbeatAt_ = now;
        if (claimRefused_) {
            log_.info("claim accepted after an earlier refusal");
            claimRefused_ = false;
            loggedRefusal_.clear();
        }
        // A restarted coupler assumes FULL while the unit may still sleep from the last instance.
        if (const auto reportedLevel = readBackLevel(status)) {
            commandedLevel_ = *reportedLevel;
        }
        log_.info("control verified: device state {}", stateName(status.state));
    }

    // A device that is not operating refuses mode writes.
    const bool deviceNotOperating = !isOperating(status);
    if (requestedLevel != commandedLevel_) {
        if (deviceNotOperating) {
            if (!busyReported_) {
                log_.warning("level {} requested while the device is {}: not commanded",
                             name(requestedLevel),
                             stateName(status.state));
                busyReported_ = true;
            }
        } else {
            log_.info("commanding level {}", name(requestedLevel));
            busyReported_ = false;
            actions.push_back({WriteAction::Kind::Mode, modeValue(requestedLevel)});
            lastCommandedLevel_ = commandedLevel_;
            commandedLevel_ = requestedLevel;
            lastModeWriteAt_ = now;
            pending_ = true;
        }
    } else if (pending_) {
        const auto reportedLevel = readBackLevel(status);
        if (reportedLevel == commandedLevel_) {
            pending_ = false;
            log_.debug("level {} read back", name(commandedLevel_));
        } else if (now - lastModeWriteAt_ >= settings_.verifyTimeout) {
            log_.warning("level {} not read back within {} ms: commanding FULL",
                         name(commandedLevel_),
                         settings_.verifyTimeout.count());
            pending_ = false;
            errorStreak_++;
            cycleFailed_ = true;
            lastCommandedLevel_ = commandedLevel_;
            commandedLevel_ = Level::Full;
            if (!deviceNotOperating) {
                actions.push_back({WriteAction::Kind::Mode, ModeFull});
                lastModeWriteAt_ = now;
                pending_ = true;
            }
        }
    }

    // Only on a healthy cycle: a stalled heartbeat is the fail-safe (the device's watchdog returns the unit to FULL).
    if (errorStreak_ == 0 && now - lastHeartbeatAt_ >= settings_.heartbeat) {
        actions.push_back({WriteAction::Kind::Heartbeat, heartbeatCounter_++});
        lastHeartbeatAt_ = now;
    }
    return actions;
}

void
DeviceController::noteLinkDown()
{
    scanSeen_ = false;
    frozen_ = false;
    cycleFailed_ = false;
    if (state_ != ControlState::Disconnected) {
        log_.warning("link down: the heartbeat stalls, the device watchdog returns the unit to FULL");
        state_ = ControlState::Disconnected;
        pending_ = false;
    }
    errorStreak_++;
}

void
DeviceController::noteLinkOk()
{
    if (!std::exchange(cycleFailed_, false)) {
        errorStreak_ = 0;
    }
}

void
DeviceController::noteWriteError(const WriteAction& action, WriteFailure failure, SteadyTime ts)
{
    if (action.kind == WriteAction::Kind::Claim && failure == WriteFailure::Refused) {
        claimRefused_ = true;
        claimRefusedAt_ = ts;
        return;
    }
    errorStreak_++;
    cycleFailed_ = true;
    if (action.kind == WriteAction::Kind::Mode) {
        commandedLevel_ = lastCommandedLevel_;
        pending_ = false;
    }
}

void
DeviceController::warnRefusalOnce(const Status& status)
{
    std::string reason;
    if (!status.remoteEnabled) {
        reason = "remote control is switched off at the unit";
    } else if (status.controlOwner != 0 && status.controlOwner != settings_.clientId) {
        reason = fmt::format("the unit is controlled by client {}", status.controlOwner);
    } else {
        reason = "the unit reports no reason";  // refused, but the status shows neither case
    }
    if (reason != loggedRefusal_) {
        log_.warning("claim refused: {}; retrying every {} ms", reason, settings_.claimRetry.count());
        loggedRefusal_ = std::move(reason);
    }
}

}  // namespace coupler::abatement
