#!/usr/bin/env python3
"""plot_run.py - plots one run of the closed loop from its log.

The input is the console log of scripts/demo.sh (FabSim, SubfabSim and Coupler lines share one file;
a log of the coupler alone works too, with fewer details). Nothing is measured here: every curve
is read from the log lines the components write anyway.

Usage: scripts/plot_run.py LOG [-o OUT.png] [--show]

Panels (one shared time axis, seconds since the first line):
  1. gas phases per chamber (EDA GAS_ON / GAS_OFF), with the tool's feed state as a band
  2. level of the unit: commanded by the coupler and actual (simulator state)
  3. idle hints: the real idle time (from the hint to the next start) against the expected one,
     with the trust state of the coupler as a band
  4. cumulative verified savings (time at a reduced level, fuel)
Lines starting with "=== SCENARIO" (written by the fail-safe checks) are drawn as vertical marks.
"""

import argparse
import re
import sys
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

LINE = re.compile(r"^\w{3} +\d+ (\d\d):(\d\d):(\d\d\.\d+) (\w+) *: \w+ *: (\S+) *: (.*)$")
MARK = re.compile(r"^=== SCENARIO (\d\d):(\d\d):(\d\d\.\d+): (.*)$")
GAS = re.compile(r"\] \S+ (PM\d+) +GAS_(ON|OFF)")
FEED = re.compile(r"\[eda\] feed (UP|DOWN|CONNECTING|RESYNCING)")
COMMANDED = re.compile(r"commanding level (\w+)")
STATE = re.compile(r"state -> (\w+)")
STATUS = re.compile(r"status: (\w+) target")
HINT = re.compile(r"idle hint: expected ([\d.]+) s, real ([\d.]+) s: (ok|EARLY START)")
INTERVAL = re.compile(r"savings interval: ([\d.]+) s at \w+: fuel (-?[\d.]+) sl")

# Height of a unit state in panel 2; the ramps between two levels sit in between.
LEVEL_Y = {
    "STARTING": 0.0,
    "FAULT": -1.0,
    "FULL": 0.0,
    "RAMPING_DOWN": 0.5,
    "WAKING": 0.5,
    "SLEEP1": 1.0,
    "SLEEP2": 2.0,
}
FEED_COLOR = {"UP": "#7fb77e", "DOWN": "#d9534f", "CONNECTING": "#e8c872", "RESYNCING": "#e8c872"}

Steps = list[tuple[float, float]]


class Run:
    """Everything the plot needs, read from the log."""

    def __init__(self) -> None:
        self.end = 0.0
        self.gas: dict[str, list[tuple[float, float]]] = {}
        self.feed: list[tuple[float, str]] = []
        self.commanded: Steps = []
        self.actual: Steps = []
        self.polled: Steps = []
        self.hints: list[tuple[float, float, float, bool]] = []  # start of the idle time, real, expected, early
        self.trust: list[tuple[float, bool]] = []
        self.savings: list[tuple[float, float, float]] = []  # time, seconds at a reduced level, fuel
        self.marks: list[tuple[float, str]] = []


def seconds_of_day(hours: str, minutes: str, seconds: str) -> float:
    return int(hours) * 3600 + int(minutes) * 60 + float(seconds)


def parse(path: Path) -> Run:
    run = Run()
    open_gas: dict[str, float] = {}
    first: float | None = None
    previous = 0.0
    day = 0.0

    def clock(hours: str, minutes: str, seconds: str) -> float:
        nonlocal first, previous, day
        value = seconds_of_day(hours, minutes, seconds) + day
        if value < previous - 3600:  # past midnight
            day += 86400.0
            value += 86400.0
        previous = max(previous, value)
        if first is None:
            first = value
        return value - first

    for text in path.read_text(errors="replace").splitlines():
        mark = MARK.match(text)
        if mark:
            run.marks.append((clock(*mark.group(1, 2, 3)), mark.group(4)))
            continue
        line = LINE.match(text)
        if not line:
            continue
        now = clock(*line.group(1, 2, 3))
        run.end = max(run.end, now)
        component, message = line.group(4), line.group(6)

        if component == "SubfabSim":
            state = STATE.search(message)
            if state and state.group(1) in LEVEL_Y:
                run.actual.append((now, LEVEL_Y[state.group(1)]))
            continue
        if component != "Coupler":
            continue

        if match := GAS.search(message):
            chamber, edge = match.groups()
            if edge == "ON":
                open_gas[chamber] = now
            elif chamber in open_gas:
                run.gas.setdefault(chamber, []).append((open_gas.pop(chamber), now))
        elif match := FEED.search(message):
            run.feed.append((now, match.group(1)))
        elif match := COMMANDED.search(message):
            run.commanded.append((now, LEVEL_Y.get(match.group(1), 0.0)))
        elif match := STATUS.search(message):
            if match.group(1) in LEVEL_Y:
                run.polled.append((now, LEVEL_Y[match.group(1)]))
        elif match := HINT.search(message):
            real = float(match.group(2))
            run.hints.append((now - real, real, float(match.group(1)), match.group(3) != "ok"))
            if match.group(3) != "ok":
                run.trust.append((now, False))
        elif "idle hint: trusted from now on" in message:
            run.trust.append((now, True))
        elif "trust lost" in message:
            run.trust.append((now, False))
        elif match := INTERVAL.search(message):  # each sleep interval as it ends: the total grows in steps
            seconds, fuel = float(match.group(1)), float(match.group(2))
            last = run.savings[-1] if run.savings else (0.0, 0.0, 0.0)
            run.savings.append((now, last[1] + seconds, last[2] + fuel))

    for chamber, start in open_gas.items():
        run.gas.setdefault(chamber, []).append((start, run.end))
    return run


def draw_steps(axis, steps: Steps, end: float, **style) -> None:
    if steps:
        axis.step([t for t, _ in steps] + [end], [y for _, y in steps] + [steps[-1][1]], where="post", **style)


def band(axis, changes: list[tuple[float, str]], end: float, colors: dict[str, str], low: float, high: float) -> None:
    for index, (start, name) in enumerate(changes):
        stop = changes[index + 1][0] if index + 1 < len(changes) else end
        axis.axvspan(start, stop, ymin=low, ymax=high, color=colors.get(name, "#cccccc"), lw=0)


def plot(run: Run, title: str):
    figure, (gas, level, hint, savings) = plt.subplots(
        4, 1, figsize=(13, 10), sharex=True, gridspec_kw={"height_ratios": [1.3, 1.3, 1.3, 1.0]}
    )
    figure.suptitle(title)
    end = max(run.end, 1.0)

    # 1. gas phases per chamber, feed state as a band at the bottom
    chambers = sorted(run.gas)
    for row, chamber in enumerate(chambers):
        gas.broken_barh([(a, b - a) for a, b in run.gas[chamber]], (row + 0.1, 0.8), color="#4a7fb5")
    gas.set_yticks([row + 0.5 for row in range(len(chambers))] + [-0.5])
    gas.set_yticklabels(chambers + ["feed"])
    gas.set_ylim(-0.9, max(len(chambers), 1))
    band(gas, run.feed, end, FEED_COLOR, 0.0, 0.1)
    gas.set_title("gas phases (EDA); band: feed up (green), connecting (yellow), down (red)", fontsize=9, loc="left")

    # 2. commanded and actual level
    draw_steps(level, run.actual or run.polled, end, color="#4a7fb5", lw=2.5, label="actual (unit)")
    draw_steps(level, run.commanded, end, color="#d98a2b", lw=1.5, ls="--", label="commanded (coupler)")
    level.set_yticks([0, 0.5, 1, 2])
    level.set_yticklabels(["FULL", "ramp", "SLEEP1", "SLEEP2"])
    level.legend(loc="upper right", fontsize=8)
    level.set_title("level of the abatement unit", fontsize=9, loc="left")

    # 3. idle hints against the real idle time, trust as a band
    for start, real, expected, early in run.hints:
        color = "#d9534f" if early else "#7fb77e"
        hint.barh(1.0, real, left=start, height=0.4, color=color, alpha=0.8)
        hint.plot([start + expected, start + expected], [0.65, 1.35], color="black", lw=2)
    trust = [(t, "trusted" if value else "not trusted") for t, value in run.trust]
    trust.insert(0, (0.0, "not trusted"))
    band(hint, trust, end, {"trusted": "#7fb77e", "not trusted": "#d9d9d9"}, 0.0, 0.12)
    hint.set_yticks([0.0, 1.0])
    hint.set_yticklabels(["trust", "idle time"])
    hint.set_ylim(-0.3, 1.6)
    hint.set_title(
        "idle time: bar = real (green ok, red early start), black mark = announced by the tool", fontsize=9, loc="left"
    )

    # 4. verified savings: the sum of the savings intervals the coupler logs when a sleep ends
    if run.savings:
        points = [(0.0, 0.0, 0.0)] + run.savings
        times = [t for t, _, _ in points] + [end]
        seconds = [s for _, s, _ in points]
        fuel = [f for _, _, f in points]
        savings.step(times, seconds + seconds[-1:], where="post", color="#4a7fb5", label="time at a reduced level [s]")
        twin = savings.twinx()
        twin.step(times, fuel + fuel[-1:], where="post", color="#d98a2b", label="fuel saved [sl]")
        savings.legend(loc="upper left", fontsize=8)
        twin.legend(loc="center left", fontsize=8)
    savings.set_title("cumulative verified savings (read back from the unit)", fontsize=9, loc="left")
    savings.set_xlabel("seconds since the start of the log")

    for axis in (gas, level, hint, savings):
        axis.set_xlim(0, end)
        for time, label in run.marks:
            axis.axvline(time, color="#7b3fa0", lw=1, ls=":")
        axis.grid(axis="x", alpha=0.25)
    for time, label in run.marks:
        gas.text(time, gas.get_ylim()[1], " " + label, rotation=90, va="top", fontsize=7, color="#7b3fa0")
    figure.tight_layout()
    return figure


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("log", type=Path, help="console log of scripts/demo.sh (or of the coupler)")
    parser.add_argument("-o", "--output", type=Path, help="image file (default: the log name with .png)")
    args = parser.parse_args()

    run = parse(args.log)
    if run.end <= 0.0:
        print(f"{args.log}: no log lines found", file=sys.stderr)
        return 1
    output = args.output or args.log.with_suffix(".png")
    plot(run, args.log.name).savefig(output, dpi=110)
    print(f"wrote {output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
