// The addresses are fixed by the device. Everything is written with FC06; the device applies a write at its next scan.
#pragma once

#include <cstdint>

namespace coupler::abatement {

// Accepted only from the lease holder, and only while the unit is operating.
inline constexpr std::uint16_t ModeCommandAddress = 100;

// Write a value that changes. When it stalls for the device's watchdog time, the device drops
// control and returns to FULL by itself.
inline constexpr std::uint16_t HeartbeatAddress = 101;

// The lease is bound to the TCP connection, so after a reconnect the claim must be written again.
inline constexpr std::uint16_t ControlClaimAddress = 102;

inline constexpr std::uint16_t ModeFull = 0;
inline constexpr std::uint16_t ModeSleep1 = 1;
inline constexpr std::uint16_t ModeSleep2 = 2;

}  // namespace coupler::abatement
