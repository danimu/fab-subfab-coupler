// abatement_status.h - the abatement unit's 28-register status block (Modbus guide §20, architecture §6).
// Pure decoding: registers in, a typed status or a Semantic error out.
#pragma once

#include "modbus_codec.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>

namespace abatement {

// Input registers (FC04), read as one block
inline constexpr std::uint16_t StatusAddress = 0;
inline constexpr std::uint16_t StatusSize = 28;

enum class State : std::uint16_t {
    Full = 0,
    Sleep1 = 1,
    Sleep2 = 2,
    Waking = 3,
    Stop = 4,
    Starting = 5,
    RampingDown = 6,
    Stopping = 7,
    Fault = 9
};

const char*
stateName(State state);
std::optional<State>
stateFromCode(std::uint16_t code);

struct Status
{
    State state = State::Stop;
    State target = State::Stop;  ///< effective target; STOP while stopping, stopped or faulted
    double transitionRemainingS = 0;
    std::uint16_t heartbeatEcho = 0;
    std::uint16_t controlOwner = 0;  ///< client ID holding the lease, 0 = nobody
    std::uint16_t faultCode = 0;
    std::uint16_t scanCounter = 0;

    // status bits (register 1)
    bool ready = false;  ///< actual state is FULL: the interlock permits gas
    bool fault = false;
    bool remoteEnabled = false;
    bool watchdogTripped = false;
    bool controlHeld = false;
    bool inTransition = false;
    bool scanOverrun = false;

    // process values (registers 8..17, float32)
    float fuelSlm = 0, o2Slm = 0, n2Slm = 0, waterLpm = 0, burnerC = 0;

    // totalizers and uptime (registers 18..27, uint32)
    std::uint32_t fuelTotalSl = 0, o2TotalSl = 0, n2TotalSl = 0, waterTotalL = 0, uptimeS = 0;
};

/// Semantic error when the block has the wrong size or a state code is unknown.
modbus::Outcome<Status>
decodeStatus(std::span<const std::uint16_t> registers);

/// One line for the log.
std::string
summary(const Status& status);

}  // namespace abatement
