#!/usr/bin/env python3
"""Simulated SubFab abatement unit as a Modbus TCP server. Run: python3 simulation/subfab.py [config]

Input registers (FC04), unit 1, one block of 28 (reference = address + 30001):
  0 actual_state    0 FULL 1 SLEEP1 2 SLEEP2 3 WAKING 4 STOP 5 STARTING
                    6 RAMPING_DOWN 7 STOPPING 9 FAULT
  1 status_bits     bit 0 ready, 1 fault, 2 remote_enabled, 3 watchdog_tripped,
                    4 control_held, 5 in_transition, 6 scan_overrun
  2 target_level    3 transition_remaining (x10 s)   4 heartbeat_echo
  5 control_owner   6 fault_code                     7 scan_counter (+1 per scan)
  8..17   fuel_slm, o2_slm, n2_slm, water_lpm, burner_c          float32, low word first
  18..27  fuel_total_sl, o2_total_sl, n2_total_sl, water_total_l, uptime_s
                                                                  uint32, low word first
Holding registers (FC03 read, FC06 write):
  100 mode_command (0 FULL, 1 SLEEP1, 2 SLEEP2)   101 heartbeat   102 control_claim

A Modbus write only changes the input image; it takes effect at the next scan.
"""

import asyncio
import json
import struct
import sys
import time
from typing import Any, Awaitable, Callable, Dict, List, Optional, Set, Tuple

import simconfig as sc
import simlog as sl

Values = Tuple[float, ...]  # one value per entry of MEDIA
Event = Tuple[float, str]
ConnectionId = int
LocalAction = Tuple[str, int]  # (operation, argument)

FULL: int = 0
SLEEP1: int = 1
SLEEP2: int = 2
WAKING: int = 3
STOP: int = 4
STARTING: int = 5
RAMPING_DOWN: int = 6
STOPPING: int = 7
FAULT: int = 9
NAMES: Dict[int, str] = {
    FULL: "FULL",
    SLEEP1: "SLEEP1",
    SLEEP2: "SLEEP2",
    WAKING: "WAKING",
    STOP: "STOP",
    STARTING: "STARTING",
    RAMPING_DOWN: "RAMPING_DOWN",
    STOPPING: "STOPPING",
    FAULT: "FAULT",
}
LEVELS: Dict[str, int] = {  # a higher code is a deeper sleep: the transition direction depends on it
    "FULL": FULL,
    "SLEEP1": SLEEP1,
    "SLEEP2": SLEEP2,
}
STABLE: Tuple[int, ...] = (FULL, SLEEP1, SLEEP2)
MEDIA: Tuple[str, ...] = (
    "fuel_slm",
    "o2_slm",
    "n2_slm",
    "water_lpm",
    "burner_c",
)  # the first four are totalized
TOTALIZED_MEDIA_COUNT: int = 4

ILLEGAL_FUNCTION: int = 0x01
ILLEGAL_DATA_ADDRESS: int = 0x02
ILLEGAL_DATA_VALUE: int = 0x03
SERVER_DEVICE_FAILURE: int = 0x04
SERVER_DEVICE_BUSY: int = 0x06
GATEWAY_TARGET_FAILED: int = 0x0B

INPUT_BLOCK: int = 28
IR_STATE: int = 0
IR_BITS: int = 1
IR_TARGET: int = 2
IR_REMAINING: int = 3
IR_OWNER: int = 5
BIT_READY: int = 1 << 0
HR_MODE: int = 100
HR_HEARTBEAT: int = 101
HR_CLAIM: int = 102
FOREIGN_CONNECTION: ConnectionId = -1


def _levels_schema() -> Dict[str, Any]:
    medium: Dict[str, Any] = {medium_name: sc.Num(0.0) for medium_name in MEDIA}
    return {
        "FULL": dict(medium),
        "SLEEP1": dict(medium),
        "SLEEP2": dict(medium),
        "STOP": dict(medium),
    }


SCHEMA: Dict[str, Any] = {
    "network": {
        "host": sc.Str(),
        "modbus_port": sc.Int(1, 65535),
        "control_port": sc.Int(1, 65535),
    },
    "unit": {
        "id": sc.Int(1, 247),
        "boot": sc.Str(("STOP", "STARTING", "FULL")),
        "default_level": sc.Str(("FULL", "SLEEP1", "SLEEP2")),
        "levels_enabled": sc.List_(sc.Str(("SLEEP1", "SLEEP2"))),
    },
    "scan": {
        "period_s": sc.Num(0.0, 1.0, lo_open=True),
        "overrun_s": sc.Num(0.0, lo_open=True),
    },
    "watchdog_timeout_s": sc.Num(0.0, lo_open=True),
    "durations_s": {
        "start": sc.Num(0.0, lo_open=True),
        "stop": sc.Num(0.0, lo_open=True),
        "ramp_down": sc.Map(sc.Num(0.0, lo_open=True)),
        "wake": sc.Map(sc.Num(0.0, lo_open=True)),
    },
    "levels": _levels_schema(),
    "interlock": {
        "enabled": sc.Bool(),
        "target_host": sc.Str(),
        "target_port": sc.Int(1, 65535),
        "period_s": sc.Num(0.0, lo_open=True),
    },
    "log": {"level": sc.Str(tuple(sl.LEVELS)), "file": sc.Str(allow_empty=True)},
}


def cross_checks(document: Dict[str, Any]) -> List[str]:
    errors: List[str] = []
    unit: Dict[str, Any] = document["unit"]
    enabled_levels: List[str] = unit["levels_enabled"]
    if unit["default_level"] != "FULL" and unit["default_level"] not in enabled_levels:
        errors.append("unit.default_level: must be FULL or an enabled level")
    scan_period_s: float = document["scan"]["period_s"]
    if not document["scan"]["overrun_s"] > scan_period_s:
        errors.append("scan.overrun_s: must be > scan.period_s")
    if not document["watchdog_timeout_s"] >= 5 * scan_period_s:
        errors.append("watchdog_timeout_s: must be at least 5 scan periods")
    level_order: List[str] = ["FULL"] + [name for name in ("SLEEP1", "SLEEP2") if name in enabled_levels]
    durations: Dict[str, Any] = document["durations_s"]
    for index, upper in enumerate(level_order):
        for lower in level_order[index + 1 :]:
            for group, key in (("ramp_down", upper + "_" + lower), ("wake", lower + "_" + upper)):
                if key not in durations[group]:
                    errors.append("durations_s.%s.%s: missing key" % (group, key))
    return errors


class Config:
    def __init__(self, document: Dict[str, Any]) -> None:
        durations_s: Dict[str, Any] = document["durations_s"]
        network: Dict[str, Any] = document["network"]
        self.host: str = network["host"]
        self.modbus_port: int = network["modbus_port"]
        self.control_port: int = network["control_port"]
        self.unit_id: int = document["unit"]["id"]
        self.boot: str = document["unit"]["boot"]
        self.default_level: int = LEVELS[document["unit"]["default_level"]]
        self.enabled_levels: Set[int] = {FULL} | {LEVELS[name] for name in document["unit"]["levels_enabled"]}
        self.scan_period_s: float = float(document["scan"]["period_s"])  # protocol timings are never scaled
        self.scan_overrun_s: float = float(document["scan"]["overrun_s"])
        self.watchdog_timeout_s: float = float(document["watchdog_timeout_s"])
        self.start_duration_s: float = float(durations_s["start"])
        self.stop_duration_s: float = float(durations_s["stop"])
        self.transition_durations_s: Dict[Tuple[int, int], float] = {}  # (from, to) -> seconds
        for group in ("ramp_down", "wake"):
            for key, duration_s in durations_s[group].items():
                from_name, to_name = key.split("_")
                self.transition_durations_s[(LEVELS[from_name], LEVELS[to_name])] = float(duration_s)
        levels: Dict[str, Dict[str, float]] = document["levels"]
        self.values_by_state: Dict[int, Values] = {
            code: tuple(float(levels[name][medium_name]) for medium_name in MEDIA)
            for name, code in list(LEVELS.items()) + [("STOP", STOP)]
            if name in levels
        }
        self.values_by_state[FAULT] = self.values_by_state[STOP]
        interlock: Dict[str, Any] = document["interlock"]
        self.interlock_target: Optional[Tuple[str, int]] = (
            (interlock["target_host"], interlock["target_port"]) if interlock["enabled"] else None
        )
        self.interlock_period_s: float = float(interlock["period_s"])
        self.log_level: str = document["log"]["level"]
        self.log_file: str = document["log"]["file"]


def load_config(path: str) -> Config:
    return Config(sc.load(path, SCHEMA, cross_checks))


class Transition:
    __slots__ = ("reported_state", "destination", "start_s", "end_s", "start_values")

    def __init__(
        self, reported_state: int, destination: int, start_s: float, end_s: float, start_values: Values
    ) -> None:
        self.reported_state: int = reported_state
        self.destination: int = destination
        self.start_s: float = start_s
        self.end_s: float = end_s
        self.start_values: Values = start_values


class AbatementModel:
    def __init__(self, config: Config, now: float) -> None:
        self.config: Config = config
        self.applied_until_s: float = now
        self.stable_state: int = FULL if config.boot == "FULL" else STOP
        self.transition: Optional[Transition] = None
        self.target_level: int = config.default_level
        self.fault_code: int = 0
        self.totalizers: List[float] = [0.0] * TOTALIZED_MEDIA_COUNT
        self.state_history: List[Tuple[float, int]] = []
        self._last_reported_state: int = self.reported_state()
        if config.boot == "STARTING":
            self._begin(STARTING, FULL, config.start_duration_s, now)

    def reported_state(self) -> int:
        return self.transition.reported_state if self.transition is not None else self.stable_state

    def remaining_s(self, now: float) -> float:
        self.advance(now)
        return max(self.transition.end_s - now, 0.0) if self.transition is not None else 0.0

    def values_at(self, time_s: float) -> Values:
        if self.transition is None:
            return self.config.values_by_state[self.stable_state]
        transition: Transition = self.transition
        fraction: float = min(max((time_s - transition.start_s) / (transition.end_s - transition.start_s), 0.0), 1.0)
        return tuple(
            start + (end - start) * fraction
            for start, end in zip(transition.start_values, self.config.values_by_state[transition.destination])
        )

    def advance(self, now: float) -> None:
        while True:
            if self.transition is not None and now >= self.transition.end_s:
                self._accumulate(self.applied_until_s, self.transition.end_s)
                self.applied_until_s = self.transition.end_s
                self.stable_state, self.transition = self.transition.destination, None
                self._note_state_change(self.applied_until_s)
                continue
            if self.transition is None and self.stable_state in STABLE and self.target_level != self.stable_state:
                self._begin_level_change(self.applied_until_s)  # starts where the last step ended, not at now
                continue
            break
        self._accumulate(self.applied_until_s, now)
        self.applied_until_s = max(self.applied_until_s, now)

    def set_target(self, level: int, now: float) -> None:
        self.advance(now)
        self.target_level = level
        self.advance(now)

    def local_start(self, now: float) -> bool:
        self.advance(now)
        if self.stable_state != STOP or self.transition is not None:
            return False
        self._begin(STARTING, FULL, self.config.start_duration_s, now)
        return True

    def local_stop(self, now: float) -> bool:
        self.advance(now)
        if (
            self.stable_state == FAULT
            or (self.transition is None and self.stable_state == STOP)
            or (self.transition is not None and self.transition.reported_state == STOPPING)
        ):
            return False
        self._begin(STOPPING, STOP, self.config.stop_duration_s, now)
        return True

    def trip(self, code: int, now: float) -> None:
        self.advance(now)
        self.transition, self.stable_state, self.fault_code = None, FAULT, code
        self._note_state_change(now)

    def reset(self, now: float) -> bool:
        self.advance(now)
        if self.stable_state != FAULT:
            return False
        self.stable_state, self.fault_code = STOP, 0
        self._note_state_change(now)
        return True

    def _begin_level_change(self, start_s: float) -> None:
        source: int = self.stable_state
        destination: int = self.target_level
        reported_state: int = RAMPING_DOWN if destination > source else WAKING
        duration_s: float = self.config.transition_durations_s[(source, destination)]
        self._begin(reported_state, destination, duration_s, start_s)

    def _begin(self, reported_state: int, destination: int, duration_s: float, start_s: float) -> None:
        start_values: Values = self.values_at(start_s)
        self.transition = Transition(reported_state, destination, start_s, start_s + duration_s, start_values)
        self._note_state_change(start_s)

    def _accumulate(self, from_s: float, to_s: float) -> None:
        if to_s <= from_s:
            return
        values_from: Values = self.values_at(from_s)
        values_to: Values = self.values_at(to_s)
        for index in range(TOTALIZED_MEDIA_COUNT):  # flows are per minute; the trapezoid is exact for linear ramps
            self.totalizers[index] += (values_from[index] + values_to[index]) / 2.0 * (to_s - from_s) / 60.0

    def _note_state_change(self, time_s: float) -> None:
        reported_state: int = self.reported_state()
        if reported_state != self._last_reported_state:
            self.state_history.append((time_s, reported_state))
            self._last_reported_state = reported_state


class ControlLease:
    def __init__(self) -> None:
        self.owner: int = 0  # client ID, 0 = nobody
        self.connection: Optional[ConnectionId] = None
        self.remote_enabled: bool = True

    def holds(self, connection: ConnectionId) -> bool:
        return self.owner != 0 and connection == self.connection

    def claim(self, connection: ConnectionId, client_id: int) -> Tuple[int, str]:
        """Return (exception code, outcome): outcome is new, takeover, renewed, released or none."""
        if client_id == 0:
            if self.owner == 0:
                return 0, "none"
            if not self.holds(connection):
                return ILLEGAL_DATA_VALUE, "none"
            self.drop()
            return 0, "released"
        if not self.remote_enabled or self.owner not in (0, client_id):
            return ILLEGAL_DATA_VALUE, "none"
        # The owner survives a disconnect, so the same client ID must be able to take over on a new connection.
        outcome: str = "new" if self.owner == 0 else ("renewed" if connection == self.connection else "takeover")
        self.owner, self.connection = client_id, connection
        return 0, outcome

    def drop(self) -> None:
        self.owner, self.connection = 0, None

    def set_remote_enabled(self, enabled: bool) -> None:
        self.remote_enabled = enabled
        if not enabled:
            self.drop()


class Watchdog:
    def __init__(self, timeout_s: float) -> None:
        self.timeout_s: float = timeout_s
        self.armed: bool = False
        self.last_kick_s: float = 0.0

    def arm(self, now: float) -> None:
        self.armed, self.last_kick_s = True, now

    def disarm(self) -> None:
        self.armed = False

    def kick(self, now: float) -> None:
        self.last_kick_s = now

    def expired(self, now: float) -> bool:
        return self.armed and now - self.last_kick_s >= self.timeout_s


class AbatementDevice:
    def __init__(self, config: Config, unit_id: int, now: float) -> None:
        self.config: Config = config
        self.unit_id: int = unit_id
        self.started_at_s: float = now
        self.model: AbatementModel = AbatementModel(config, now)
        self.lease: ControlLease = ControlLease()
        self.watchdog: Watchdog = Watchdog(config.watchdog_timeout_s)
        self.mode_command: int = config.default_level
        self.heartbeat: int = 0
        self.local_actions: List[LocalAction] = []
        self.heartbeat_at_last_scan: int = 0
        self.watchdog_tripped: bool = False
        self.scan_overrun: bool = False
        self.scan_counter: int = 0
        self.last_scan_s: Optional[float] = None
        # Simulation hooks set by the control plane; the attribute names are the control-plane operation names.
        self.fail: bool = False
        self.offline: bool = False
        self.ignore_commands: bool = False
        self.delay_ms: int = 0
        self.frozen: bool = False  # the controller is halted, Modbus still answers
        self.events: List[Event] = []
        self.output: List[int] = [0] * INPUT_BLOCK
        self.scan(now)

    def scan(self, now: float) -> None:
        if self.last_scan_s is not None and now - self.last_scan_s > self.config.scan_overrun_s:
            self.scan_overrun = True
            self.events.append((now, "scan overrun: %.0f ms since the last scan" % ((now - self.last_scan_s) * 1000)))
        self.last_scan_s = now
        self.scan_counter = (self.scan_counter + 1) & 0xFFFF

        for operation, argument in self.local_actions:
            self._apply_local(operation, argument, now)
        self.local_actions.clear()

        if self.lease.owner != 0:
            if self.heartbeat != self.heartbeat_at_last_scan:
                self.heartbeat_at_last_scan = self.heartbeat
                self.watchdog.kick(now)
            if self.watchdog.expired(now):
                self.events.append(
                    (
                        now,
                        "watchdog: heartbeat unchanged for %.1f s, control dropped" % (now - self.watchdog.last_kick_s),
                    )
                )
                self.lease.drop()
                self.watchdog.disarm()
                self.watchdog_tripped = True

        target_level: int = self.mode_command if self.lease.owner != 0 else self.config.default_level
        self.model.set_target(target_level, now)
        self.output = self._output_image(now)

    def _apply_local(self, operation: str, argument: int, now: float) -> None:
        model: AbatementModel = self.model
        done: bool = True
        if operation == "start":
            done = model.local_start(now)
        elif operation == "stop":
            done = model.local_stop(now)
        elif operation == "trip":
            model.trip(argument, now)
        elif operation == "reset":
            done = model.reset(now) or self.scan_overrun  # clearing only the overrun latch is not ignored
            self.scan_overrun = False
        elif operation == "remote":
            self.lease.set_remote_enabled(bool(argument))
            if not argument:
                self.watchdog.disarm()
        label: str = operation + {
            "trip": " code %d" % argument,
            "remote": " on" if argument else " off",
        }.get(operation, "")
        self.events.append(
            (now, "local %s%s" % (label, "" if done else " ignored in " + NAMES[model.reported_state()]))
        )

    def _output_image(self, now: float) -> List[int]:
        model: AbatementModel = self.model
        state: int = model.reported_state()
        status_bits: int = (
            (state == FULL)
            | (state == FAULT) << 1
            | self.lease.remote_enabled << 2
            | self.watchdog_tripped << 3
            | (self.lease.owner != 0) << 4
            | (model.transition is not None) << 5
            | self.scan_overrun << 6
        )
        target_level: int = STOP if state in (STOPPING, STOP, FAULT) else model.target_level
        remaining_tenths_s: int = min(int(model.remaining_s(now) * 10 + 0.5), 0xFFFF)
        registers: List[int] = [
            state,
            status_bits,
            target_level,
            remaining_tenths_s,
            self.heartbeat,
            self.lease.owner,
            model.fault_code,
            self.scan_counter,
        ]
        for value in model.values_at(now):
            high_word, low_word = struct.unpack(">HH", struct.pack(">f", value))
            registers += [low_word, high_word]
        for count in [int(total) for total in model.totalizers] + [int(now - self.started_at_s)]:
            registers += [count & 0xFFFF, (count >> 16) & 0xFFFF]
        return registers

    def holding_image(self) -> List[int]:
        return [self.mode_command, self.heartbeat, self.lease.owner]

    def write_mode(self, connection: ConnectionId, value: int, now: float) -> int:
        if value not in self.config.enabled_levels:
            return ILLEGAL_DATA_VALUE
        if not self.lease.holds(connection):
            return ILLEGAL_DATA_VALUE
        state: int = self.output[IR_STATE]  # the state of the last scan, as a PLC would see it
        if state in (STARTING, STOPPING):
            return SERVER_DEVICE_BUSY
        if state in (STOP, FAULT):
            return SERVER_DEVICE_FAILURE
        if not self.ignore_commands:
            self.mode_command = value
        return 0

    def write_heartbeat(self, connection: ConnectionId, value: int, now: float) -> int:
        if not self.lease.holds(connection):
            return ILLEGAL_DATA_VALUE
        self.heartbeat = value
        return 0

    def write_claim(self, connection: ConnectionId, value: int, now: float) -> int:
        code, outcome = self.lease.claim(connection, value)
        if code != 0:
            return code
        if outcome == "new":  # a new owner starts from the safe level
            self.mode_command = self.config.default_level
        if outcome in ("new", "takeover"):
            self.heartbeat_at_last_scan = self.heartbeat
            self.watchdog.arm(now)
            self.watchdog_tripped = False
            self.events.append(
                (now, "control %s by client %d" % ("claimed" if outcome == "new" else "taken over", value))
            )
        if outcome == "released":
            self.watchdog.disarm()
            self.events.append((now, "control released"))
        return 0

    def force_claim(self, client_id: int, now: float) -> None:
        """A foreign master takes control and never sends a heartbeat."""
        self.lease.owner, self.lease.connection = client_id, FOREIGN_CONNECTION
        self.mode_command = self.config.default_level
        self.heartbeat_at_last_scan = self.heartbeat
        self.watchdog.arm(now)


def exception_pdu(function_code: int, exception_code: int) -> bytes:
    return bytes([(function_code | 0x80) & 0xFF, exception_code])


def handle_pdu(device: AbatementDevice, connection: ConnectionId, unit: int, pdu: bytes, now: float) -> bytes:
    function_code: int = pdu[0] if pdu else 0
    if unit != device.unit_id or device.offline:
        return exception_pdu(function_code, GATEWAY_TARGET_FAILED)
    if function_code not in (0x03, 0x04, 0x06):
        return exception_pdu(function_code, ILLEGAL_FUNCTION)
    if len(pdu) != 5:
        return exception_pdu(function_code, ILLEGAL_DATA_VALUE)
    address, argument = struct.unpack(">HH", pdu[1:5])  # argument: quantity for reads, value for FC06
    if function_code in (0x03, 0x04):
        if not 1 <= argument <= 125:
            return exception_pdu(function_code, ILLEGAL_DATA_VALUE)
        first_address, end_address = (0, INPUT_BLOCK) if function_code == 0x04 else (HR_MODE, HR_CLAIM + 1)
        if address < first_address or address + argument > end_address:
            return exception_pdu(function_code, ILLEGAL_DATA_ADDRESS)
        if device.fail:
            return exception_pdu(function_code, SERVER_DEVICE_FAILURE)
        block: List[int] = device.output if function_code == 0x04 else device.holding_image()
        registers: List[int] = block[address - first_address : address - first_address + argument]
        return struct.pack(">BB%dH" % argument, function_code, 2 * argument, *registers)
    if address not in (HR_MODE, HR_HEARTBEAT, HR_CLAIM):
        return exception_pdu(function_code, ILLEGAL_DATA_ADDRESS)
    if device.fail:
        return exception_pdu(function_code, SERVER_DEVICE_FAILURE)
    writers: Dict[int, Callable[[ConnectionId, int, float], int]] = {
        HR_MODE: device.write_mode,
        HR_HEARTBEAT: device.write_heartbeat,
        HR_CLAIM: device.write_claim,
    }
    exception_code: int = writers[address](connection, argument, now)
    return (
        exception_pdu(function_code, exception_code) if exception_code else pdu
    )  # a successful FC06 echoes the request


unit_log = sl.get_logger("unit")


class Runtime:
    def __init__(self, device: AbatementDevice) -> None:
        self.device: AbatementDevice = device
        self.config: Config = device.config
        self.last_connection_id: ConnectionId = 0

    def log(self, event_s: float, text: str) -> None:
        unit_log.info(
            "%s", text, extra=sl.at(sl.wall_from_monotonic(event_s), t="%.3f" % (event_s - self.device.started_at_s))
        )

    def drain(self) -> None:
        model: AbatementModel = self.device.model
        # At equal times, the event sorts before the state change it causes.
        lines: List[Tuple[float, int, str]] = [(event_s, 0, text) for event_s, text in self.device.events]
        lines += [(event_s, 1, "state -> %s" % NAMES[state]) for event_s, state in model.state_history]
        for event_s, _, text in sorted(lines, key=lambda line: (line[0], line[1])):
            self.log(event_s, text)
        model.state_history.clear()
        self.device.events.clear()

    async def scan_loop(self) -> None:
        period_s: float = self.config.scan_period_s
        next_scan_s: float = time.monotonic()
        while True:
            next_scan_s += period_s
            await asyncio.sleep(max(0.0, next_scan_s - time.monotonic()))
            now: float = time.monotonic()
            if now - next_scan_s > period_s:  # far behind: skip the missed periods
                next_scan_s = now
            if not self.device.frozen:
                self.device.scan(now)
            self.drain()

    async def modbus_connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        self.last_connection_id += 1
        connection: ConnectionId = self.last_connection_id
        peer: Tuple[str, int] = writer.get_extra_info("peername")
        self.log(time.monotonic(), "client %d connected from %s:%d" % (connection, peer[0], peer[1]))
        try:
            while True:
                transaction_id, protocol_id, length, unit = struct.unpack(">HHHB", await reader.readexactly(7))
                if protocol_id != 0 or not 2 <= length <= 254:
                    self.log(time.monotonic(), "client %d: invalid MBAP header, closing" % connection)
                    break
                pdu: bytes = await reader.readexactly(length - 1)
                now: float = time.monotonic()
                response: bytes = handle_pdu(self.device, connection, unit, pdu, now)
                self.drain()
                if self.device.delay_ms:
                    await asyncio.sleep(self.device.delay_ms / 1000.0)
                writer.write(struct.pack(">HHHB", transaction_id, 0, len(response) + 1, unit) + response)
                await writer.drain()
                is_heartbeat: bool = pdu[0] == 0x06 and pdu[1:3] == b"\x00\x65"
                if response[0] & 0x80 or (pdu[0] == 0x06 and not is_heartbeat):
                    detail: str = ("EXCEPTION 0x%02X" % response[1]) if response[0] & 0x80 else "OK"
                    write_details: str = " addr=%d value=%d" % struct.unpack(">HH", pdu[1:5]) if pdu[0] == 0x06 else ""
                    self.log(
                        now,
                        "client %d tid=%d unit=%d fc=0x%02X%s -> %s"
                        % (connection, transaction_id, unit, pdu[0], write_details, detail),
                    )
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        finally:
            self.log(time.monotonic(), "client %d disconnected" % connection)
            writer.close()

    async def control_connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        while True:
            line: bytes = await reader.readline()
            if not line:
                break
            reply: Dict[str, Any]
            try:
                reply = self.control_command(json.loads(line), time.monotonic())
            except (ValueError, KeyError, TypeError) as error:
                reply = {"ok": False, "error": str(error)}
            self.drain()
            writer.write((json.dumps(reply) + "\n").encode())
            await writer.drain()
        writer.close()

    def control_command(self, command: Dict[str, Any], now: float) -> Dict[str, Any]:
        device: AbatementDevice = self.device
        operation: str = command["op"]
        self.log(now, "control plane: %s" % json.dumps(command))
        if operation in ("start", "stop", "reset"):
            device.local_actions.append((operation, 0))
            return {"ok": True, "queued": True}
        if operation == "trip":
            device.local_actions.append((operation, int(command.get("code", 1))))
            return {"ok": True, "queued": True}
        if operation == "remote":
            device.local_actions.append((operation, int(bool(command["on"]))))
            return {"ok": True, "queued": True}
        if operation in ("fail", "offline", "ignore_commands", "frozen"):
            setattr(device, operation, bool(command["on"]))
            return {"ok": True}
        if operation == "delay":
            device.delay_ms = int(command["ms"])
            return {"ok": True}
        if operation == "claim_as":
            device.force_claim(int(command["id"]), now)
            return {"ok": True}
        if operation == "status":
            registers: List[int] = device.output
            return {
                "ok": True,
                "state": NAMES[registers[IR_STATE]],
                "target": NAMES[registers[IR_TARGET]],
                "remaining_s": registers[IR_REMAINING] / 10.0,
                "owner": registers[IR_OWNER],
                "status_bits": registers[IR_BITS],
                "scan_counter": device.scan_counter,
                "values": dict(
                    zip(MEDIA, (round(value, 3) for value in device.model.values_at(device.model.applied_until_s)))
                ),
                "totals": [int(total) for total in device.model.totalizers],
            }
        return {"ok": False, "error": "unknown op %r" % operation}

    async def interlock(self, host: str, port: int) -> None:
        while True:
            try:
                _, writer = await asyncio.open_connection(host, port)
                sequence = 0
                while True:
                    ready: bool = bool(self.device.output[IR_BITS] & BIT_READY)
                    writer.write(struct.pack(">IB", sequence, 1 if ready else 0))
                    await writer.drain()
                    sequence = (sequence + 1) & 0xFFFFFFFF
                    await asyncio.sleep(self.config.interlock_period_s)
            except OSError:
                await asyncio.sleep(1.0)

    async def run(self) -> None:
        config: Config = self.config
        servers: List[asyncio.AbstractServer] = [
            await asyncio.start_server(self.modbus_connection, config.host, config.modbus_port),
            await asyncio.start_server(self.control_connection, config.host, config.control_port),
        ]
        self.log(
            time.monotonic(),
            "abatement unit %d: Modbus %s:%d, control plane %s:%d, scan %d ms"
            % (
                config.unit_id,
                config.host,
                config.modbus_port,
                config.host,
                config.control_port,
                round(config.scan_period_s * 1000),
            ),
        )
        self.drain()
        jobs: List[Awaitable[None]] = [server.serve_forever() for server in servers]
        jobs.append(self.scan_loop())
        if config.interlock_target:
            jobs.append(self.interlock(*config.interlock_target))
        await asyncio.gather(*jobs)


def main() -> None:
    try:
        config: Config = load_config(sc.config_path("config/subfab_sim.yaml"))
    except sc.ConfigError as error:
        sys.exit(str(error))
    sl.setup(sl.SUBFAB_SIM, config.log_level, config.log_file)
    runtime: Runtime = Runtime(AbatementDevice(config, config.unit_id, time.monotonic()))
    try:
        asyncio.run(runtime.run())
    except KeyboardInterrupt:
        unit_log.info("shutting down")


if __name__ == "__main__":
    main()
