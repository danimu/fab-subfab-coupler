#!/usr/bin/env python3
"""
abatement_sim.py - Simulated SubFab abatement unit exposed as a Modbus TCP server.
Python 3.8+; asyncio, struct, json, plus PyYAML for the config file.
Run: python3 simulation/subfab.py [config/subfab_sim.yaml]

The unit runs on its own: it boots, starts and runs at FULL with no client.
A client may claim control (holding 102), keep a heartbeat (101) and request
SLEEP1 or SLEEP2 (100). Without a changing heartbeat it returns to FULL by itself.
Start, stop, trip and reset are local actions on the control plane (JSON lines).

Like a PLC, the unit works in a scan cycle (default 100 ms): read the input image
(holding registers, local actions), run the logic (watchdog, lease, state machine),
write the output image (input registers, interlock). Modbus only reads and writes
these images; a write takes effect at the next scan.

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
"""

import asyncio
import json
import struct
import sys
import time
from typing import Any, Awaitable, Callable, Dict, List, Optional, Set, Tuple

import simconfig as sc
import simlog as sl

# ---------------------------------------------------------------- types
Values = Tuple[float, ...]  # one value per entry of MEDIA
Event = Tuple[float, str]  # (time, text) for the log
ConnId = int  # one per Modbus connection; FOREIGN_CONN for claim_as
LocalAction = Tuple[str, int]  # (op, argument) queued by the control plane

# ---------------------------------------------------------------- states and codes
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
LEVELS: Dict[str, int] = {
    "FULL": FULL,
    "SLEEP1": SLEEP1,
    "SLEEP2": SLEEP2,
}  # code = depth
STABLE: Tuple[int, ...] = (FULL, SLEEP1, SLEEP2)
MEDIA: Tuple[str, ...] = (
    "fuel_slm",
    "o2_slm",
    "n2_slm",
    "water_lpm",
    "burner_c",
)  # first four totalized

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
FOREIGN_CONN: ConnId = -1  # pseudo-connection of a foreign master (control plane claim_as)
OVERRUN_FAULT_CODE: int = 90  # fault code when scan_overrun_trip is set


# ---------------------------------------------------------------- configuration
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
        "overrun_trip": sc.Bool(),
    },
    "watchdog_timeout_s": sc.Num(0.0, lo_open=True),
    "time_scale": sc.Num(0.0, lo_open=True),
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
        "chambers": sc.List_(sc.Str()),
        "period_s": sc.Num(0.0, lo_open=True),
    },
    "log": {"level": sc.Str(tuple(sl.LEVELS)), "file": sc.Str(allow_empty=True), "verbose_requests": sc.Bool()},
}


def cross_checks(doc: Dict[str, Any]) -> List[str]:
    """Rules that span several keys; run only when the schema check passed."""
    errs: List[str] = []
    unit: Dict[str, Any] = doc["unit"]
    enabled: List[str] = unit["levels_enabled"]
    if unit["default_level"] != "FULL" and unit["default_level"] not in enabled:
        errs.append("unit.default_level: must be FULL or an enabled level")
    period: float = doc["scan"]["period_s"]
    if not doc["scan"]["overrun_s"] > period:
        errs.append("scan.overrun_s: must be > scan.period_s")
    if not doc["watchdog_timeout_s"] >= 5 * period:
        errs.append("watchdog_timeout_s: must be at least 5 scan periods")
    order: List[str] = ["FULL"] + [name for name in ("SLEEP1", "SLEEP2") if name in enabled]
    durations: Dict[str, Any] = doc["durations_s"]
    for index, upper in enumerate(order):
        for lower in order[index + 1 :]:
            for group, key in (("ramp_down", upper + "_" + lower), ("wake", lower + "_" + upper)):
                if key not in durations[group]:
                    errs.append("durations_s.%s.%s: missing key" % (group, key))
    return errs


class Config:
    """Validated, immutable view of a subfab_sim YAML document; process durations already scaled."""

    def __init__(self, doc: Dict[str, Any]) -> None:
        time_scale: float = float(doc["time_scale"])
        durations_s: Dict[str, Any] = doc["durations_s"]
        network: Dict[str, Any] = doc["network"]
        self.host: str = network["host"]
        self.modbus_port: int = network["modbus_port"]
        self.control_port: int = network["control_port"]
        self.unit_id: int = doc["unit"]["id"]
        self.boot: str = doc["unit"]["boot"]
        self.default: int = LEVELS[doc["unit"]["default_level"]]
        self.enabled: Set[int] = {FULL} | {LEVELS[name] for name in doc["unit"]["levels_enabled"]}
        self.scan_period_s: float = float(doc["scan"]["period_s"])  # protocol timings: never scaled
        self.scan_overrun_s: float = float(doc["scan"]["overrun_s"])
        self.scan_overrun_trip: bool = doc["scan"]["overrun_trip"]
        self.watchdog_s: float = float(doc["watchdog_timeout_s"])
        self.start_s: float = durations_s["start"] / time_scale  # process timings: scaled
        self.stop_s: float = durations_s["stop"] / time_scale
        self.durations: Dict[Tuple[int, int], float] = {}  # (from, to) -> seconds
        for group in ("ramp_down", "wake"):
            for key, sec in durations_s[group].items():
                from_name, to_name = key.split("_")
                self.durations[(LEVELS[from_name], LEVELS[to_name])] = sec / time_scale
        levels: Dict[str, Dict[str, float]] = doc["levels"]
        self.values: Dict[int, Values] = {
            code: tuple(float(levels[name][medium_name]) for medium_name in MEDIA)
            for name, code in list(LEVELS.items()) + [("STOP", STOP)]
            if name in levels
        }
        self.values[FAULT] = self.values[STOP]
        interlock: Dict[str, Any] = doc["interlock"]
        self.interlock: Optional[Tuple[str, int]] = (
            (interlock["target_host"], interlock["target_port"]) if interlock["enabled"] else None
        )
        self.interlock_chambers: List[str] = list(interlock["chambers"])
        self.interlock_period_s: float = float(interlock["period_s"])
        self.log_level: str = doc["log"]["level"]
        self.log_file: str = doc["log"]["file"]
        self.verbose_requests: bool = doc["log"]["verbose_requests"]


def load_config(path: str) -> Config:
    return Config(sc.load(path, SCHEMA, cross_checks))


# ---------------------------------------------------------------- model (pure: every method takes `now`)
class Transition:
    __slots__ = ("via", "dst", "t0", "t1", "v0")

    def __init__(self, via: int, dst: int, t0: float, t1: float, v0: Values) -> None:
        self.via: int = via  # reported state while it runs: WAKING, RAMPING_DOWN, ...
        self.dst: int = dst  # stable state reached at t1
        self.t0: float = t0
        self.t1: float = t1
        self.v0: Values = v0  # process values at t0


class AbatementModel:
    """States, timed transitions, process values and totalizers (guide section 18)."""

    def __init__(self, cfg: Config, now: float) -> None:
        self.cfg: Config = cfg
        self.t: float = now  # time up to which everything is applied
        self.state: int = FULL if cfg.boot == "FULL" else STOP  # last stable state
        self.trans: Optional[Transition] = None  # transition in progress, or None
        self.target: int = cfg.default  # effective target, set by the scan
        self.fault_code: int = 0
        self.slow: float = 1.0  # control-plane fault: stretch transitions
        self.totals: List[float] = [0.0, 0.0, 0.0, 0.0]
        self.history: List[Tuple[float, int]] = []  # (time, reported state), for the log
        self._reported: int = self.reported_now()
        if cfg.boot == "STARTING":
            self._begin(STARTING, FULL, cfg.start_s, now)

    # --- queries
    def reported_now(self) -> int:
        return self.trans.via if self.trans is not None else self.state

    def state_at(self, now: float) -> int:
        self.advance(now)
        return self.reported_now()

    def remaining(self, now: float) -> float:
        self.advance(now)
        return max(self.trans.t1 - now, 0.0) if self.trans is not None else 0.0

    def values_at(self, time_s: float) -> Values:
        if self.trans is None:
            return self.cfg.values[self.state]
        transition: Transition = self.trans
        fraction: float = min(max((time_s - transition.t0) / (transition.t1 - transition.t0), 0.0), 1.0)
        return tuple(
            start + (end - start) * fraction for start, end in zip(transition.v0, self.cfg.values[transition.dst])
        )

    # --- time
    def advance(self, now: float) -> None:
        """Apply everything that happened up to `now`, in order (section 18.3, rule 6)."""
        while True:
            if self.trans is not None and now >= self.trans.t1:
                self._accumulate(self.t, self.trans.t1)  # totalizers up to the exact end
                self.t = self.trans.t1
                self.state, self.trans = self.trans.dst, None
                self._note(self.t)
                continue
            if self.trans is None and self.state in STABLE and self.target != self.state:
                self._begin_level_change(self.t)  # starts at self.t, not at now
                continue
            break
        self._accumulate(self.t, now)
        self.t = max(self.t, now)

    def set_target(self, level: int, now: float) -> None:
        self.advance(now)
        self.target = level
        self.advance(now)

    # --- local actions (control plane, applied by the scan)
    def local_start(self, now: float) -> bool:
        self.advance(now)
        if self.state != STOP or self.trans is not None:
            return False
        self._begin(STARTING, FULL, self.cfg.start_s, now)
        return True

    def local_stop(self, now: float) -> bool:
        self.advance(now)
        if (
            self.state == FAULT
            or (self.trans is None and self.state == STOP)
            or (self.trans is not None and self.trans.via == STOPPING)
        ):
            return False
        self._begin(STOPPING, STOP, self.cfg.stop_s, now)
        return True

    def trip(self, code: int, now: float) -> None:
        self.advance(now)
        self.trans, self.state, self.fault_code = None, FAULT, code
        self._note(now)

    def reset(self, now: float) -> bool:
        self.advance(now)
        if self.state != FAULT:
            return False
        self.state, self.fault_code = STOP, 0
        self._note(now)
        return True

    # --- internals
    def _begin_level_change(self, start_s: float) -> None:
        src: int = self.state
        dst: int = self.target
        via: int = RAMPING_DOWN if dst > src else WAKING
        self._begin(via, dst, self.cfg.durations[(src, dst)] * self.slow, start_s)

    def _begin(self, via: int, dst: int, duration: float, start_s: float) -> None:
        v0: Values = self.values_at(start_s)  # start from the values at this instant
        self.trans = Transition(via, dst, start_s, start_s + duration, v0)
        self._note(start_s)

    def _accumulate(self, t0: float, t1: float) -> None:
        if t1 <= t0:
            return
        v0: Values = self.values_at(t0)
        v1: Values = self.values_at(t1)
        for index in range(4):  # flows per minute; trapezoid is exact for linear ramps
            self.totals[index] += (v0[index] + v1[index]) / 2.0 * (t1 - t0) / 60.0

    def _note(self, time_s: float) -> None:
        reported: int = self.reported_now()
        if reported != self._reported:
            self.history.append((time_s, reported))
            self._reported = reported


# ---------------------------------------------------------------- control: lease and watchdog (pure)
class ControlLease:
    """Who may control the unit: one client ID, bound to the connection it claimed on (section 19)."""

    def __init__(self) -> None:
        self.owner: int = 0  # client ID, 0 = nobody
        self.conn: Optional[ConnId] = None  # connection the owner claimed on
        self.remote: bool = True  # local/remote switch on the panel

    def holds(self, conn: ConnId) -> bool:
        return self.owner != 0 and conn == self.conn

    def claim(self, conn: ConnId, client_id: int) -> Tuple[int, str]:
        """Return (exception code, outcome): outcome is new, takeover, renewed, released or none."""
        if client_id == 0:  # release
            if self.owner == 0:
                return 0, "none"
            if not self.holds(conn):
                return ILLEGAL_DATA_VALUE, "none"
            self.drop()
            return 0, "released"
        if not self.remote or self.owner not in (0, client_id):
            return ILLEGAL_DATA_VALUE, "none"
        outcome: str = "new" if self.owner == 0 else ("renewed" if conn == self.conn else "takeover")
        self.owner, self.conn = client_id, conn
        return 0, outcome

    def drop(self) -> None:
        self.owner, self.conn = 0, None

    def set_remote(self, enabled: bool) -> None:
        self.remote = enabled
        if not enabled:
            self.drop()


class Watchdog:
    """A timer that expires unless it is kicked; it knows nothing about Modbus or leases."""

    def __init__(self, timeout_s: float) -> None:
        self.timeout_s: float = timeout_s
        self.armed: bool = False
        self.last_kick: float = 0.0

    def arm(self, now: float) -> None:
        self.armed, self.last_kick = True, now

    def disarm(self) -> None:
        self.armed = False

    def kick(self, now: float) -> None:
        self.last_kick = now

    def expired(self, now: float) -> bool:
        return self.armed and now - self.last_kick >= self.timeout_s


# ---------------------------------------------------------------- device: process image + scan (pure)
class AbatementDevice:
    """The unit's controller. Modbus reads and writes the process image; scan() runs the logic."""

    def __init__(self, cfg: Config, unit_id: int, now: float) -> None:
        self.cfg: Config = cfg
        self.unit_id: int = unit_id
        self.t_start: float = now
        self.model: AbatementModel = AbatementModel(cfg, now)
        self.lease: ControlLease = ControlLease()
        self.watchdog: Watchdog = Watchdog(cfg.watchdog_s)
        # input image: written by Modbus and the control plane, read by the next scan
        self.mode_command: int = cfg.default
        self.heartbeat: int = 0
        self.local_actions: List[LocalAction] = []
        # logic state
        self.heartbeat_seen: int = 0  # heartbeat value at the previous scan
        self.watchdog_tripped: bool = False
        self.scan_overrun: bool = False
        self.scan_counter: int = 0
        self.last_scan: Optional[float] = None
        # simulation hooks (control plane), not part of the device
        self.fail: bool = False
        self.offline: bool = False
        self.ignore_commands: bool = False
        self.delay_ms: int = 0
        self.frozen: bool = False  # controller halted, Modbus still answers
        self.events: List[Event] = []  # drained by the runtime
        # output image: read by Modbus and the interlock
        self.output: List[int] = [0] * INPUT_BLOCK
        self.scan(now)

    # --- the scan cycle
    def scan(self, now: float) -> None:
        """One controller cycle: inputs -> logic -> output image."""
        if self.last_scan is not None and now - self.last_scan > self.cfg.scan_overrun_s:
            self.scan_overrun = True  # the simulated hardware watchdog
            self.events.append(
                (
                    now,
                    "scan overrun: %.0f ms since the last scan" % ((now - self.last_scan) * 1000),
                )
            )
            if self.cfg.scan_overrun_trip:
                self.model.trip(OVERRUN_FAULT_CODE, now)
        self.last_scan = now
        self.scan_counter = (self.scan_counter + 1) & 0xFFFF

        for op, arg in self.local_actions:  # 1. local inputs, in order of arrival
            self._apply_local(op, arg, now)
        self.local_actions.clear()

        if self.lease.owner != 0:  # 2. watchdog: has the heartbeat changed?
            if self.heartbeat != self.heartbeat_seen:
                self.heartbeat_seen = self.heartbeat
                self.watchdog.kick(now)
            if self.watchdog.expired(now):
                self.events.append(
                    (
                        now,
                        "watchdog: heartbeat unchanged for %.1f s, control dropped" % (now - self.watchdog.last_kick),
                    )
                )
                self.lease.drop()
                self.watchdog.disarm()
                self.watchdog_tripped = True

        target: int = self.mode_command if self.lease.owner != 0 else self.cfg.default
        self.model.set_target(target, now)  # 3. state machine
        self.output = self._output_image(now)  # 4. outputs

    def _apply_local(self, op: str, arg: int, now: float) -> None:
        model: AbatementModel = self.model
        done: bool = True
        if op == "start":
            done = model.local_start(now)
        elif op == "stop":
            done = model.local_stop(now)
        elif op == "trip":
            model.trip(arg, now)
        elif op == "reset":  # clears a fault and the overrun latch
            done = model.reset(now) or self.scan_overrun
            self.scan_overrun = False
        elif op == "remote":
            self.lease.set_remote(bool(arg))
            if not arg:
                self.watchdog.disarm()
        label: str = op + {
            "trip": " code %d" % arg,
            "remote": " on" if arg else " off",
        }.get(op, "")
        self.events.append(
            (
                now,
                "local %s%s" % (label, "" if done else " ignored in " + NAMES[model.reported_now()]),
            )
        )

    def _output_image(self, now: float) -> List[int]:
        model: AbatementModel = self.model
        state: int = model.reported_now()
        bits: int = (
            (state == FULL)
            | (state == FAULT) << 1
            | self.lease.remote << 2
            | self.watchdog_tripped << 3
            | (self.lease.owner != 0) << 4
            | (model.trans is not None) << 5
            | self.scan_overrun << 6
        )
        target: int = STOP if state in (STOPPING, STOP, FAULT) else model.target
        remaining: int = min(int(model.remaining(now) * 10 + 0.5), 0xFFFF)
        regs: List[int] = [
            state,
            bits,
            target,
            remaining,
            self.heartbeat,
            self.lease.owner,
            model.fault_code,
            self.scan_counter,
        ]
        for value in model.values_at(now):
            hi, lo = struct.unpack(">HH", struct.pack(">f", value))
            regs += [lo, hi]  # low word first
        for count in [int(total) for total in model.totals] + [int(now - self.t_start)]:
            regs += [count & 0xFFFF, (count >> 16) & 0xFFFF]  # low word first
        return regs

    # --- Modbus side: reads return the last output image, writes go into the input image
    def holding_image(self) -> List[int]:
        return [self.mode_command, self.heartbeat, self.lease.owner]

    def write_mode(self, conn: ConnId, value: int, now: float) -> int:
        if value not in self.cfg.enabled:
            return ILLEGAL_DATA_VALUE
        if not self.lease.holds(conn):
            return ILLEGAL_DATA_VALUE
        state: int = self.output[IR_STATE]  # judged on the last scan's state
        if state in (STARTING, STOPPING):
            return SERVER_DEVICE_BUSY
        if state in (STOP, FAULT):
            return SERVER_DEVICE_FAILURE
        if not self.ignore_commands:
            self.mode_command = value
        return 0

    def write_heartbeat(self, conn: ConnId, value: int, now: float) -> int:
        if not self.lease.holds(conn):
            return ILLEGAL_DATA_VALUE
        self.heartbeat = value  # the next scan compares it with the last one
        return 0

    def write_claim(self, conn: ConnId, value: int, now: float) -> int:
        code, outcome = self.lease.claim(conn, value)
        if code != 0:
            return code
        if outcome == "new":  # a new owner starts from the safe level
            self.mode_command = self.cfg.default
        if outcome in ("new", "takeover"):
            self.heartbeat_seen = self.heartbeat
            self.watchdog.arm(now)
            self.watchdog_tripped = False
            self.events.append(
                (
                    now,
                    "control %s by client %d" % ("claimed" if outcome == "new" else "taken over", value),
                )
            )
        if outcome == "released":
            self.watchdog.disarm()
            self.events.append((now, "control released"))
        return 0

    def force_claim(self, client_id: int, now: float) -> None:
        """Control-plane hook: a foreign master takes control (it will not send heartbeats)."""
        self.lease.owner, self.lease.conn = client_id, FOREIGN_CONN
        self.mode_command = self.cfg.default
        self.heartbeat_seen = self.heartbeat
        self.watchdog.arm(now)


# ---------------------------------------------------------------- Modbus PDU codec (pure)
def exception_pdu(fc: int, code: int) -> bytes:
    return bytes([(fc | 0x80) & 0xFF, code])


def handle_pdu(dev: AbatementDevice, conn: ConnId, unit: int, pdu: bytes, now: float) -> bytes:
    """One request PDU in, one response PDU out; checks in the order of section 20.3."""
    fc: int = pdu[0] if pdu else 0
    if unit != dev.unit_id or dev.offline:
        return exception_pdu(fc, GATEWAY_TARGET_FAILED)
    if fc not in (0x03, 0x04, 0x06):
        return exception_pdu(fc, ILLEGAL_FUNCTION)
    if len(pdu) != 5:
        return exception_pdu(fc, ILLEGAL_DATA_VALUE)
    addr, arg = struct.unpack(">HH", pdu[1:5])
    if fc in (0x03, 0x04):  # reads: arg = quantity
        if not 1 <= arg <= 125:
            return exception_pdu(fc, ILLEGAL_DATA_VALUE)
        lo, hi = (0, INPUT_BLOCK) if fc == 0x04 else (HR_MODE, HR_CLAIM + 1)
        if addr < lo or addr + arg > hi:
            return exception_pdu(fc, ILLEGAL_DATA_ADDRESS)
        if dev.fail:
            return exception_pdu(fc, SERVER_DEVICE_FAILURE)
        block: List[int] = dev.output if fc == 0x04 else dev.holding_image()
        regs: List[int] = block[addr - lo : addr - lo + arg]
        return struct.pack(">BB%dH" % arg, fc, 2 * arg, *regs)
    if addr not in (HR_MODE, HR_HEARTBEAT, HR_CLAIM):  # FC06: arg = value
        return exception_pdu(fc, ILLEGAL_DATA_ADDRESS)
    if dev.fail:
        return exception_pdu(fc, SERVER_DEVICE_FAILURE)
    writers: Dict[int, Callable[[ConnId, int, float], int]] = {
        HR_MODE: dev.write_mode,
        HR_HEARTBEAT: dev.write_heartbeat,
        HR_CLAIM: dev.write_claim,
    }
    code: int = writers[addr](conn, arg, now)
    return exception_pdu(fc, code) if code else pdu  # normal response = echo


unit_log = sl.get_logger("unit")


# ---------------------------------------------------------------- runtime: one asyncio loop, one thread
class Runtime:
    def __init__(self, dev: AbatementDevice) -> None:
        self.dev: AbatementDevice = dev
        self.cfg: Config = dev.cfg
        self.next_conn: ConnId = 0

    def log(self, event_s: float, text: str) -> None:
        """One line, stamped with the event's own time `event_s` (time.monotonic()); `t=` is the unit's uptime."""
        unit_log.info("%s", text, extra=sl.at(sl.wall_from_monotonic(event_s), t="%.3f" % (event_s - self.dev.t_start)))

    def drain(self) -> None:
        """Print what the device recorded, in time order (an event before the state it causes)."""
        model: AbatementModel = self.dev.model
        lines: List[Tuple[float, int, str]] = [(event_s, 0, text) for event_s, text in self.dev.events]
        lines += [(event_s, 1, "state -> %s" % NAMES[state]) for event_s, state in model.history]
        for event_s, _, text in sorted(lines, key=lambda line: (line[0], line[1])):
            self.log(event_s, text)
        model.history.clear()
        self.dev.events.clear()

    async def scan_loop(self) -> None:
        """The controller: one scan per period, at a fixed rate; missed periods are skipped."""
        period: float = self.dev.cfg.scan_period_s
        next_scan: float = time.monotonic()
        while True:
            next_scan += period
            await asyncio.sleep(max(0.0, next_scan - time.monotonic()))
            now: float = time.monotonic()
            if now - next_scan > period:  # far behind: resynchronize the schedule
                next_scan = now
            if not self.dev.frozen:
                self.dev.scan(now)
            self.drain()

    async def modbus_connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        self.next_conn += 1
        conn: ConnId = self.next_conn
        peer: Tuple[str, int] = writer.get_extra_info("peername")
        self.log(
            time.monotonic(),
            "client %d connected from %s:%d" % (conn, peer[0], peer[1]),
        )
        try:
            while True:
                tid, pid, length, unit = struct.unpack(">HHHB", await reader.readexactly(7))
                if pid != 0 or not 2 <= length <= 254:
                    self.log(
                        time.monotonic(),
                        "client %d: invalid MBAP header, closing" % conn,
                    )
                    break
                pdu: bytes = await reader.readexactly(length - 1)
                now: float = time.monotonic()
                rsp: bytes = handle_pdu(self.dev, conn, unit, pdu, now)
                self.drain()
                if self.dev.delay_ms:
                    await asyncio.sleep(self.dev.delay_ms / 1000.0)
                writer.write(struct.pack(">HHHB", tid, 0, len(rsp) + 1, unit) + rsp)
                await writer.drain()
                is_heartbeat: bool = pdu[0] == 0x06 and pdu[1:3] == b"\x00\x65"
                if rsp[0] & 0x80 or (pdu[0] == 0x06 and not is_heartbeat) or self.cfg.verbose_requests:
                    detail: str = ("EXCEPTION 0x%02X" % rsp[1]) if rsp[0] & 0x80 else "OK"
                    what: str = " addr=%d value=%d" % struct.unpack(">HH", pdu[1:5]) if pdu[0] == 0x06 else ""
                    self.log(
                        now,
                        "client %d tid=%d unit=%d fc=0x%02X%s -> %s" % (conn, tid, unit, pdu[0], what, detail),
                    )
        except (asyncio.IncompleteReadError, ConnectionError, OSError):
            pass
        finally:
            self.log(time.monotonic(), "client %d disconnected" % conn)
            writer.close()

    async def control_connection(self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter) -> None:
        while True:
            line: bytes = await reader.readline()
            if not line:
                break
            reply: Dict[str, Any]
            try:
                reply = self.control_command(json.loads(line), time.monotonic())
            except (ValueError, KeyError, TypeError) as exc:
                reply = {"ok": False, "error": str(exc)}
            self.drain()
            writer.write((json.dumps(reply) + "\n").encode())
            await writer.drain()
        writer.close()

    def control_command(self, cmd: Dict[str, Any], now: float) -> Dict[str, Any]:
        device: AbatementDevice = self.dev
        op: str = cmd["op"]
        self.log(now, "control plane: %s" % json.dumps(cmd))
        if op in ("start", "stop", "reset"):  # panel buttons: read by the next scan
            device.local_actions.append((op, 0))
            return {"ok": True, "queued": True}
        if op == "trip":
            device.local_actions.append((op, int(cmd.get("code", 1))))
            return {"ok": True, "queued": True}
        if op == "remote":
            device.local_actions.append((op, int(bool(cmd["on"]))))
            return {"ok": True, "queued": True}
        if op in (
            "fail",
            "offline",
            "ignore_commands",
            "frozen",
        ):  # simulation hooks act at once
            setattr(device, op, bool(cmd["on"]))
            return {"ok": True}
        if op == "delay":
            device.delay_ms = int(cmd["ms"])
            return {"ok": True}
        if op == "slow":
            device.model.slow = float(cmd["factor"])
            return {"ok": True}
        if op == "stall":  # block the loop: provokes a scan overrun
            time.sleep(int(cmd["ms"]) / 1000.0)
            return {"ok": True}
        if op == "claim_as":
            device.force_claim(int(cmd["id"]), now)
            return {"ok": True}
        if op == "status":
            regs: List[int] = device.output
            return {
                "ok": True,
                "state": NAMES[regs[IR_STATE]],
                "target": NAMES[regs[IR_TARGET]],
                "remaining_s": regs[IR_REMAINING] / 10.0,
                "owner": regs[IR_OWNER],
                "status_bits": regs[IR_BITS],
                "scan_counter": device.scan_counter,
                "values": dict(zip(MEDIA, (round(value, 3) for value in device.model.values_at(device.model.t)))),
                "totals": [int(total) for total in device.model.totals],
            }
        return {"ok": False, "error": "unknown op %r" % op}

    async def interlock(self, host: str, port: int) -> None:
        """Link C: one JSON line per period with the ready level of the last scan."""
        while True:
            try:
                _, writer = await asyncio.open_connection(host, port)
                while True:
                    ready: bool = bool(self.dev.output[IR_BITS] & BIT_READY)
                    writer.write((json.dumps({name: ready for name in self.cfg.interlock_chambers}) + "\n").encode())
                    await writer.drain()
                    await asyncio.sleep(self.cfg.interlock_period_s)
            except OSError:
                await asyncio.sleep(1.0)

    async def run(self) -> None:
        config: Config = self.cfg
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
        if config.interlock:
            jobs.append(self.interlock(*config.interlock))
        await asyncio.gather(*jobs)


def main() -> None:
    try:
        cfg: Config = load_config(sc.config_path("config/subfab_sim.yaml"))
    except sc.ConfigError as exc:
        sys.exit(str(exc))
    sl.setup(sl.SUBFAB_SIM, cfg.log_level, cfg.log_file)
    runtime: Runtime = Runtime(AbatementDevice(cfg, cfg.unit_id, time.monotonic()))
    try:
        asyncio.run(runtime.run())
    except KeyboardInterrupt:
        unit_log.info("shutting down")


if __name__ == "__main__":
    main()
