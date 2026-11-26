#include "abatement_status.h"

#include <fmt/format.h>

namespace abatement {

namespace {

// register indices inside the status block
namespace reg {
enum : std::size_t {
    State = 0,
    Bits = 1,
    Target = 2,
    Remaining = 3,
    HeartbeatEcho = 4,
    Owner = 5,
    FaultCode = 6,
    ScanCounter = 7,
    Fuel = 8,        // five float32 values: fuel, O2, N2, water, burner
    FuelTotal = 18,  // four uint32 totalizers, then uptime
};
}  // namespace reg

namespace bit {
enum : std::uint16_t {
    Ready = 1u << 0,
    Fault = 1u << 1,
    Remote = 1u << 2,
    Watchdog = 1u << 3,
    Control = 1u << 4,
    Transition = 1u << 5,
    ScanOverrun = 1u << 6,
};
}  // namespace bit

std::string
rawRegisters(std::span<const std::uint16_t> registers)
{
    std::string text;
    for (std::size_t i = 0; i < registers.size(); ++i) {
        text += fmt::format("{}{}", i == 0 ? "" : " ", registers[i]);
    }
    return text;
}

}  // namespace

const char*
stateName(State state)
{
    switch (state) {
        case State::Full:
            return "FULL";
        case State::Sleep1:
            return "SLEEP1";
        case State::Sleep2:
            return "SLEEP2";
        case State::Waking:
            return "WAKING";
        case State::Stop:
            return "STOP";
        case State::Starting:
            return "STARTING";
        case State::RampingDown:
            return "RAMPING_DOWN";
        case State::Stopping:
            return "STOPPING";
        case State::Fault:
            return "FAULT";
    }
    return "?";
}

std::optional<State>
stateFromCode(std::uint16_t code)
{
    switch (code) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6:
        case 7:
        case 9:
            return static_cast<State>(code);
        default:
            return std::nullopt;
    }
}

modbus::Outcome<Status>
decodeStatus(std::span<const std::uint16_t> registers)
{
    if (registers.size() != StatusSize) {
        return modbus::semanticError(
            fmt::format("status block has {} registers, expected {}", registers.size(), StatusSize));
    }
    const auto state = stateFromCode(registers[reg::State]);
    const auto target = stateFromCode(registers[reg::Target]);
    if (!state || !target) {
        return modbus::semanticError(fmt::format("unknown {} code {}, registers: {}",
                                                 state ? "target" : "state",
                                                 state ? registers[reg::Target] : registers[reg::State],
                                                 rawRegisters(registers)));
    }

    Status status;
    status.state = *state;
    status.target = *target;
    status.transitionRemainingS = registers[reg::Remaining] / 10.0;
    status.heartbeatEcho = registers[reg::HeartbeatEcho];
    status.controlOwner = registers[reg::Owner];
    status.faultCode = registers[reg::FaultCode];
    status.scanCounter = registers[reg::ScanCounter];

    const std::uint16_t bits = registers[reg::Bits];
    status.ready = bits & bit::Ready;
    status.fault = bits & bit::Fault;
    status.remoteEnabled = bits & bit::Remote;
    status.watchdogTripped = bits & bit::Watchdog;
    status.controlHeld = bits & bit::Control;
    status.inTransition = bits & bit::Transition;
    status.scanOverrun = bits & bit::ScanOverrun;

    status.fuelSlm = modbus::f32At(registers, reg::Fuel);
    status.o2Slm = modbus::f32At(registers, reg::Fuel + 2);
    status.n2Slm = modbus::f32At(registers, reg::Fuel + 4);
    status.waterLpm = modbus::f32At(registers, reg::Fuel + 6);
    status.burnerC = modbus::f32At(registers, reg::Fuel + 8);

    status.fuelTotalSl = modbus::u32At(registers, reg::FuelTotal);
    status.o2TotalSl = modbus::u32At(registers, reg::FuelTotal + 2);
    status.n2TotalSl = modbus::u32At(registers, reg::FuelTotal + 4);
    status.waterTotalL = modbus::u32At(registers, reg::FuelTotal + 6);
    status.uptimeS = modbus::u32At(registers, reg::FuelTotal + 8);
    return status;
}

std::string
summary(const Status& status)
{
    return fmt::format(
        "{} target={} ready={} owner={} left={:.1f}s scan={} fuel={:.1f} slm burner={:.0f} C uptime={} s",
        stateName(status.state),
        stateName(status.target),
        status.ready ? "yes" : "no",
        status.controlOwner,
        status.transitionRemainingS,
        status.scanCounter,
        status.fuelSlm,
        status.burnerC,
        status.uptimeS);
}

}  // namespace abatement
