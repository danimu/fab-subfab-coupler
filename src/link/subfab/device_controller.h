// Pure: no I/O and no clock reads; `now` is an argument. The poller's cycle executes the returned
// writes in order on the shared modbus::Client.
// A lost lease or link always goes back through Claiming, because the device binds the lease to the TCP connection.
#pragma once

#include "abatement_registers.h"
#include "abatement_status.h"
#include "decision.h"
#include "logging/logger.h"
#include "tool_state.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace coupler::abatement {

enum class ControlState { Disconnected, Claiming, Controlled };

const char*
name(ControlState state);

enum class WriteFailure : std::uint8_t { Refused, Transport };

struct WriteAction
{
    enum class Kind { Claim, Heartbeat, Mode };

    Kind kind = Kind::Heartbeat;
    std::uint16_t value = 0;

    std::uint16_t address() const noexcept;
};

std::string
describe(const WriteAction& action);

class DeviceController
{
public:
    struct Settings
    {
        std::uint16_t clientId = 0;
        std::chrono::milliseconds heartbeat{500};
        std::chrono::milliseconds verifyTimeout{10000};
        std::chrono::milliseconds frozenAfter{1000};
        std::chrono::milliseconds claimRetry{2000};
        unsigned errorStreakLimit = 3;
    };

    DeviceController(Settings settings, logging::Logger log);

    core::DeviceView deviceView(const Status& status) const;

    // The order of the returned writes matters: a wake command comes before the heartbeat.
    std::vector<WriteAction> step(const Status& status, core::Level requestedLevel, core::SteadyTime now);

    void noteStatus(const Status& status, core::SteadyTime now);

    // The fail-safe: no writes happen, so the heartbeat stalls and the device's watchdog returns the unit to FULL.
    void noteLinkDown();

    void noteLinkOk();

    void noteWriteError(const WriteAction&, WriteFailure, core::SteadyTime);

    WriteAction releaseAction() const { return {WriteAction::Kind::Claim, 0}; }

    bool frozen() const noexcept { return frozen_; }

private:
    void warnRefusalOnce(const Status& status);

    Settings settings_;
    logging::Logger log_;
    ControlState state_ = ControlState::Disconnected;
    core::Level commandedLevel_ = core::Level::Full;
    core::Level lastCommandedLevel_ = core::Level::Full;
    core::SteadyTime lastHeartbeatAt_{};
    core::SteadyTime lastModeWriteAt_{};
    core::SteadyTime scanChangedAt_{};
    std::uint16_t lastScanCounter_ = 0;
    bool scanSeen_ = false;
    bool frozen_ = false;
    std::uint16_t heartbeatCounter_ = 1;
    bool pending_ = false;  // a mode write is waiting for its read-back
    bool busyReported_ = false;
    bool cycleFailed_ = false;
    unsigned errorStreak_ = 0;
    bool claimRefused_ = false;
    core::SteadyTime claimRefusedAt_{};
    std::string loggedRefusal_;
};

}  // namespace coupler::abatement
