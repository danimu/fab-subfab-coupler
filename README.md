# Coupler

A C++ supervisory loop that puts a semiconductor fab's *abatement unit* to sleep while the *process tool* is idle, and wakes it in time. A prototype with two Python simulators, for presentation and education.

- **Problem:** an *abatement unit* burns fuel, O₂, N₂ and water at full power, even when the *process tool* next to it is idle.
- **Approach:** the *coupler* follows the *process tool* over an EDA-style gRPC feed and asks the *abatement unit* over Modbus TCP for a sleep level, but only when the idle gap is provably long enough.
- **Rule number one:** never cost production time. Whenever anything is doubtful, the *abatement unit* stays at, or returns to, FULL.

```
    fab_sim (Python)                       coupler (C++)                      subfab_sim (Python)
┌──────────────────────┐              ┌──────────────────────┐              ┌──────────────────────┐
│     process tool     │  EDA / gRPC  │      supervisor      │  Modbus TCP  │    abatement unit    │
│ job queue, chambers  │─────────────>│ tool state, forecast │─────────────>│ FULL, SLEEP1, SLEEP2 │
│ gas steps, idle hint │              │  decision, control   │              │   lease, watchdog    │
└───────────┬──────────┘              └──────────────────────┘              └───────────┬──────────┘
            ▲                                                                           │
            └────────────── interlock: abatement unit ready (optional) ─────────────────┘
```

## Contents

- [Quick start](#quick-start)
- [What the showcase shows](#what-the-showcase-shows)
- [Design decisions](#design-decisions)
- [What it saves, and when it saves nothing](#what-it-saves-and-when-it-saves-nothing)
- [Running the parts](#running-the-parts)
- [Build and tests](#build-and-tests)
- [Configuration](#configuration)
- [Limits](#limits)
- [License](#license)

## Quick start

Needs Linux, GCC 13+ (C++20+) or Clang 16+, Python 3.10+ and internet access. The first build compiles gRPC from source and takes a long time; later runs reuse the cache.

```shell
scripts/setup.sh      # venv, dependencies, build, unit tests, Python stubs
scripts/demo.sh       # fab_sim + subfab_sim + coupler in one console; Ctrl-C stops all three
```

In the demo log, look for `decision:` (what the *coupler* wants and why), `idle hint:` (each announced idle time against the real one), `commanding level` and `savings interval`. To plot a run:

```shell
stdbuf -oL -eL scripts/demo.sh > run.log 2>&1    # Ctrl-C after a few minutes
scripts/plot_run.py run.log                      # writes run.png: gas phases, abatement unit level, idle hints, savings
```

The first savings appear after about 2.5 minutes, because the *coupler* trusts the *process tool*'s idle hint only after two correct ones in a row.

## What the showcase shows

The demo is a closed loop. The *coupler* is the real program; the *process tool* and the *abatement unit* are simulators. The *abatement unit* can run at one of three levels:

| Level | What the *abatement unit* does | Fuel use (demo) | Ramp down / wake up (demo) |
|---|---|---|---|
| **FULL** | Normal operation: burner at full power, ready for gas at any moment | 18 slm | none |
| **SLEEP1** | Light saving: burner and water flow reduced | 8 slm | 2 s / 2 s |
| **SLEEP2** | Deep saving: burner almost off, no water flow | 2 slm | 3 s / 4 s |

Within about three minutes the log shows:

- the *process tool* running jobs and announcing how long it will stay idle,
- the *coupler* checking each announcement against reality and starting to trust it after two correct ones,
- the *abatement unit* going down to SLEEP2 through the gap and waking ahead of the next job, with the measured savings per cycle.

Not sleeping is a result too: a busy *process tool* saves nothing, by design (see [What it saves](#what-it-saves-and-when-it-saves-nothing)). Three premises to keep in mind while you watch:

- **The idle hint is an assumption.** It is modeled on the semantics of SEMI E167 (host to *process tool*: expected idle time), but the simulated *process tool* sends it as a vendor-specific EDA event. No standard maps E167 into EDA, and no real *process tool* is known to do this. It is a premise of the showcase, not an existing interface, which is why the *coupler* trusts a hint only after it has proven right.
- **The claim contract is our own design.** One master controls the *abatement unit* at a time. The claim is bound to the TCP connection, and the owner ID survives a disconnect, so the same master can reclaim it. A foreign owner, remote control switched off and a write without a claim are all answered with the same Modbus exception (Illegal Data Value), so the *coupler* learns the cause from the status it reads back, not from the exception. The simulator is the only reference; nothing here is verified against a real device.
- **A wrong trusted hint cannot be stopped by the *coupler*.** It sees the early start afterwards and loses trust. Only the interlock (the *abatement unit*'s ready signal to the *process tool*) makes the *process tool* wait; it is implemented but off in the shipped configs (see [Limits](#limits)).

## Design decisions

Eight decisions shape the code. Each ends with a link to the details in [`src/README.md`](src/README.md).

1. **FULL is the default, and a sleep level has to be earned.** The *abatement unit* may only leave FULL if every safety condition holds: the *process tool* feed is up, every chamber's state is known, no gas is flowing, no chamber is busy, no job is open, a hold time after the last gas has passed and the *abatement unit* reports itself ready. Sleeping needs all of them plus a gap that is long enough; waking needs only one of them to fail. The decision function keeps no memory of earlier decisions and checks everything again on every cycle, so no stale flag can keep the unit asleep. The price is that its inputs must be accurate, which is what decisions 3 and 5 are for. [Details](src/README.md#how-the-loop-fails-safe)
2. **Two independent ways back to FULL.** The *coupler* commands FULL whenever a condition fails. If that command is lost, or the *coupler* dies, its heartbeat stops (it is also withheld on purpose when something looks wrong) and the *abatement unit*'s own watchdog returns it to FULL. One case has no second path: a unit whose control loop has stopped still answers Modbus, but its watchdog runs inside that loop. The *coupler* notices because the unit's scan counter stops moving, stops requesting sleep levels and discards the savings. [Details](src/README.md#how-the-loop-fails-safe)
3. **Nothing is believed until it is read back.** The controller follows the status the unit reports, not the reply to a write. A commanded level must show up in the status within a timeout; a failed write is repeated in the next cycle; repeated failures end in FULL. After a restart, the *coupler* adopts the level the unit reports instead of assuming FULL while the unit is asleep. [Details](src/README.md#how-the-loop-fails-safe)
4. **The idle hint is an assumption, and it is treated as one.** Each hint is checked against the real time to the next start and trusted only after two correct ones in a row; a single early start ends the trust at once. Without a trusted hint, the *coupler* only uses the shortest time the *process tool* needs from the start of work to the first gas, which is a lower bound, so every error points towards "gas comes earlier". Ramp-downs cannot be interrupted, so the gap must cover ramp-down, recovery and a margin. [Details](src/README.md#how-the-loop-fails-safe)
5. **The *process tool* feed is trusted only while it is provably alive.** A gap in the sequence numbers or a deactivated subscription triggers a resync; silence or a failed call triggers a reconnect with a new session. Until the first full snapshot has arrived, and while the feed is down, every chamber counts as unknown. Impossible event sequences, such as a second start without a completion, are logged as warnings and the chamber becomes unknown. [Details](src/README.md#how-the-loop-fails-safe)
6. **Savings are measured, not assumed.** The *abatement unit*'s own consumption counters are compared with what it would have used at FULL. An interval counts only while the unit is verified at a sleep level: the level it actually reports (not the one commanded), our claim held, control loop not frozen, no transition running. [Details](docs/savings.md)
7. **A pure core, and a build that enforces the layers.** The decision logic does no I/O and never reads the clock; the current time is passed in, so it is deterministic and testable without sleeps or mocks. Each directory is its own library, so a dependency that points the wrong way does not link. [Details](src/README.md#layers)
8. **One thread for the logic, errors as values.** All logic runs on one thread with coroutines; the gRPC library and the logger have their own threads and hand events over by posting. The Modbus client allows one request at a time and reports failures as values with an error class; only transport failures and malformed replies close the connection, so a second request cannot kill the first one's. [Details](src/README.md#errors)

## What it saves, and when it saves nothing

When every safety condition of decision 1 holds, the forecast decides how deep to go. With a trusted hint, the *coupler* picks the deepest level whose ramp-down, recovery and `margin_ms` fit into the gap (SLEEP2 before SLEEP1). A commanded level stays while the remaining gap is longer than its recovery plus margin, and the *abatement unit* wakes ahead of the next start otherwise. Without a trusted hint, `idle_policy: bounded` only uses `lead_time_ms`, which is shorter than any ramp, so the unit stays at FULL; `deep` goes to SLEEP1 after the hold, which saves more but may make a new job wait.

Savings need real idle time. In the demo the *process tool* processes a job in about 33 s, and `fab_sim.yaml` starts the next job `workload.job_every_s` after the previous one was *submitted*. The *coupler* can use only the idle time that is left after the hold, the tolerance and the ramp and wake times. Measured with the demo timings (`subfab_sim_demo.yaml`); the shipped `fab_sim.yaml` uses 70:

| `job_every_s` | idle time | what the *abatement unit* does | verified savings per cycle |
|---|---|---|---|
| 70 | about 37 s | SLEEP2 | about 11–13 s (about 18 % of the cycle) |
| 65 | about 32 s | SLEEP2 | 7–9 s (about 12 %) |
| 55 | about 22 s | SLEEP1 | 0–2 s (almost nothing) |
| below about 50 (estimated) | | stays at FULL (`GAP_TOO_SHORT`) | none |

A fully loaded *process tool* saves nothing, by design. The first two cycles after a start never sleep, because the trust gate needs two clean hints.

**More:** [Savings accounting](docs/savings.md) explains how the savings are measured, with a worked calculation for the 70 s case.

## Running the parts

Activate the environment first (`source .venv/bin/activate`). Every program takes one optional argument, the path of its YAML file; there are no other arguments.

```shell
python simulation/fab.py                                   # EDA gRPC server on :50051 (config/fab_sim.yaml)
python simulation/subfab.py                                # Modbus TCP :5020, control plane :7020, realistic timings
python simulation/subfab.py config/subfab_sim_demo.yaml    # same abatement unit, whole-second timings
build/Release/src/coupler                                  # config/coupler.yaml; Ctrl-C stops it and releases the claim
```

Exit codes of the coupler: 0 clean, 1 poller or shutdown-release failure, 2 usage or configuration error.

The simulators need no *coupler*. The *coupler* attaches in three stages: connect, observe (read only), control. The shipped config runs the control stage; `devices.abatement.control.enabled: false` returns to observe-only. The simulators are described in [`simulation/README.md`](simulation/README.md).

## Build and tests

`scripts/setup.sh` (or `scripts/setup.sh debug`, or `--compiler g++-14`) creates `.venv/`, picks the newest suitable compiler (GCC before Clang) and writes a Conan profile for it, installs the pinned Python packages and the C++ dependencies from `conan.lock`, builds, runs the unit tests and generates the Python gRPC stubs. Everything stays in the project folder; nothing is written to `~/.conan2` or installed system-wide. GCC 13 is the verified compiler; newer ones are expected to work, and a failed first build with an untested compiler leaves the previous build intact.

In every new shell:

```shell
source .venv/bin/activate
export CONAN_HOME="$PWD/.conan2"            # otherwise Conan uses ~/.conan2

cmake --build --preset conan-release
ctest --preset conan-release                # C++ unit tests
pytest                                      # integration tests: real processes, needs build/Release
```

Use `conan-debug` after a Debug setup. IDEs such as CLion can use the presets directly. The tests are described in [`tests/README.md`](tests/README.md).

To free disk space after a successful build (the Conan build trees take most of it; later packages are kept, but a rebuild compiles from source again):

```shell
export CONAN_HOME="$PWD/.conan2" && conan cache clean "*" --build
```

## Configuration

Each process has one YAML file in `config/` and no other settings; unit suffixes are part of the key names. The keys that matter most in `coupler.yaml` under `devices.abatement.control`:

| Key | Meaning |
|---|---|
| `heartbeat_ms` | how often the *coupler* proves it is alive (the *abatement unit*'s watchdog must see it change) |
| `hold_ms` | post-purge hold: no sleep this soon after the last gas off |
| `margin_ms` | safety margin added to a level's recovery time |
| `verify_timeout_ms` | a commanded level must be read back within this time |
| `error_streak_limit` | consecutive failed cycles before the controller falls back to FULL |
| `claim_retry_ms` | pause between claim attempts after a refusal (one warning per reason) |
| `idle_policy` | `bounded` or `deep`, see above |
| `idle_hint.trust_after`, `tolerance_ms` | the trust gate |
| `lead_time_ms`, `sleep1`, `sleep2`, `full_rate` | the *abatement unit*'s and *process tool*'s timing as the *coupler* assumes it; must match the simulators' files |

Logs use one line format in all three processes, so they can be merged with `sort`: `Mon DD HH:MM:SS.uuuuuu Component : LEVEL : subcomponent: text key=value`. Every config has a `log` section (`level`, `file`).

## Limits

What this prototype does not do, and where it is weaker than it looks:

- **Everything is simulated.** The *process tool*, the *abatement unit* and the interlock signal are Python simulators, and the savings figures come from their consumption model. A real device needs its own register map, its own timing values and a safety review. The *coupler* handles one *abatement unit* and one *process tool* with two chambers.
- **The idle hint and the claim contract are premises, not facts** (see [What the showcase shows](#what-the-showcase-shows)).
- **The interlock is switched off in the shipped configs.** When it is on, the *process tool* starts a gas step only while the *abatement unit* reports ready, so a wrong trusted hint costs waiting time instead of gas on a sleeping unit. Without it, nothing stops a gas step on a unit that is still waking. The signal is a software model of what is a hardwired contact in a real plant.
- **Timing values are copied by hand.** The shortest time from work start to first gas, the ramp-down and recovery times of both sleep levels and the consumption at FULL are written into the *coupler*'s configuration and must match the simulators' files. Learning them from completed executions is not implemented.
- **A level is never deepened once commanded, and a ramp cannot be interrupted.** A unit that went to SLEEP1 stays there even if the gap would have allowed SLEEP2, and a late wake costs the rest of the ramp plus the recovery time.
- **There is no transport security.** The EDA connection is plaintext and unauthenticated, and the credential field of the session request is reserved but unused. Modbus TCP has no authentication or encryption at all. That is acceptable against local simulators; a real plant would isolate the network, and a real *process tool* needs TLS and a credential.
- **The tests are incomplete.** The decision logic, the tool state, the Modbus layer and a start-to-shutdown smoke test are covered. The device controller, the configuration loader, the forecast, the idle-hint check and the error paths of the polling loop are not yet (see [`tests/README.md`](tests/README.md)).

## License

For evaluation use only. Use for evaluation within your organization is permitted; forking and continued use afterwards are not. See [LICENSE](LICENSE).
