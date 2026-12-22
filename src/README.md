# The coupler's source

The overview, the build and the demo are in the [root README](../README.md); its design decisions link to the sections below. This file is the technical reference: how the code is organised, how one control cycle runs, and the conventions to follow. Identifiers in code font are class, function and configuration names.

## Contents

- [Layers](#layers)
- [One control cycle](#one-control-cycle)
  - [How the loop fails safe](#how-the-loop-fails-safe)
  - [Savings accounting](#savings-accounting)
  - [Errors](#errors)
- [Conventions](#conventions)

## Layers

Each directory is its own CMake library, so the build enforces the dependency rule:

- `core/` and `utils/logging/` depend on nothing of ours (`core` uses the logging helpers for text formatting).
- `config/` depends on `core` only: the loader fills settings types that `core` defines, so `main.cpp` passes them on without copying.
- `protocol/modbus/` depends on no other library of ours.
- `link/tool/` depends on `core` and `config`; `link/subfab/` additionally on `protocol/modbus` and `utils/logging`. Links never include each other.
- `main.cpp` depends on all of them and does the wiring.

| Directory | What is in it |
|---|---|
| `main.cpp` | Loads the configuration, creates the logger, builds the objects, starts the Asio loop, handles SIGINT and SIGTERM |
| `config/` | `settings.h` (plain structs) and the YAML loader, the only user of yaml-cpp |
| `core/` | Pure logic, no I/O, no clock reads (`now` is an argument): `tool_events` (event and snapshot types), `ToolStateStore` (state of the *process tool* and its chambers), `IdleHintTracker` (verifies each announced idle time), `ForecastEngine` (how long is the gap, and where does the number come from), `decide()` (the rules), `SavingsMeter` (consumption against FULL) |
| `protocol/modbus/` | Wire format only: `MbapFramer` (byte stream to frames), `modbus_codec` (requests, replies, `Outcome<T>`, error classes), `modbus::Client` (one request in flight, timeouts) |
| `link/tool/` | `EdaClient`: gRPC session to the *process tool*, subscription, reconnect, resync; turns EDA reports into `core` events |
| `link/subfab/` | `Poller` (periodic read, executes the controller's writes), `DeviceController` (the control state machine), `Status` (decoded registers), `abatement_registers.h` (the register map) |
| `utils/logging/` | Logger, log service, console and file backend; one line format in all three processes |

Everything lives in the namespace `coupler::` (`core`, `config`, `modbus`, `abatement`, `logging`).

## One control cycle

The cycle runs every `poll_ms` on a single Asio thread (coroutines, no locks). The `EdaClient` has its own gRPC threads and posts events into that thread; the logger has its own writer thread.

```
  process tool                                        abatement unit
            │  EDA reports (gRPC)                   ^     │   Modbus TCP: status, writes
            v                                       │     v
┌─ link/tool ───────────────┐   ┌─ link/subfab ─────────────────────────────────┐
│                           │   │ Poller: reads the status, executes the writes │
│  EdaClient                │   │ DeviceController: turns a level into writes   │
│                           │   │                                               │
└───────────────────────┬───┘   └─────────────────────────┬─────────────┬───────┘
                        │ events                          │ Status      ^ requested level
                        │                                 │             │
┌─ core ────────────────┼─────────────────────────────────┼─────────────┼───────┐
│                       v                                 v             │       │
│                     ToolStateStore ── ToolView ──┐                    │       │
│                                                  ├──> decide() ───────┘       │
│ IdleHintTracker ──> ForecastEngine ── Forecast ──┘                            │
│                                                                               │
│ SavingsMeter: consumption of the abatement unit against FULL, every cycle     │
└───────────────────────────────────────────────────────────────────────────────┘
```

Boxes are the layers from the table above; arrows show what flows between them in one cycle. Each hand-over is described by a type: `ToolView`, `Forecast`, `Status`.

1. The `Poller` reads the *abatement unit*'s input registers into a `Status`.
2. `ToolStateStore` has the current `ToolView`. `IdleHintTracker` and `ForecastEngine` turn the announced idle time into a `Forecast`: a gap length and its source (unknown, lead time only, or trusted hint).
3. `decide()` returns the level the *coupler* wants and the `Reason`, which appears in the log as `decision:`. It keeps no state.
4. `DeviceController::step()` turns that wish into a list of `WriteAction`s (claim, mode, heartbeat) in the order they must be written. It never touches a socket.
5. The `Poller` executes the writes, classifies failures (`Refused` or `Transport`) and reports them back. The controller's state follows the next status read, not the reply to a write.

### How the loop fails safe

`decide()` keeps no state: its guards (feed up, chambers known, no gas, no chamber busy, no job open, hold elapsed, *abatement unit* ready) are checked again on every call, so no flag can go stale and FULL is the result whenever one fails. The price is accurate input. `ToolStateStore` reports every chamber as `Unknown` until the first snapshot has arrived and the feed is up, an impossible event sequence (`Anomaly`) is logged and makes the chamber `Unknown`, and `EdaClient` resyncs on a sequence gap and reconnects with a new session after silence or a failed call. `IdleHintTracker` trusts a hint only after `trust_after` correct ones in a row and drops the trust on an early start by more than `tolerance_ms`; without a trusted hint `ForecastEngine` falls back to `lead_time_ms`, a lower bound. `decide()` takes the deepest level whose ramp-down, recovery and `margin_ms` fit, and because a ramp cannot be interrupted it wakes the unit ahead (`WakeAhead`). The claim is bound to the TCP connection, so `DeviceController` runs `Disconnected → Claiming → Controlled`: on the first confirmed claim it adopts the level the unit reports, it retries a refused claim every `claim_retry_ms` and learns the cause from the status, because all refusals are answered with `0x03`, it repeats a failed mode write in the next cycle, and it falls back to FULL when the error streak reaches `error_streak_limit`. There are two independent ways back to FULL: the *coupler* commands it whenever a guard fails, and if that command is lost or the *coupler* dies, the heartbeat stops (it is also withheld on unhealthy cycles) and the watchdog of the *abatement unit* takes over, back to FULL.

### Savings accounting

`SavingsMeter` compares the consumption of the *abatement unit* with what it would have used at FULL, but only while it is verified at a sleep level. The formula, the rules and a worked example with the demo numbers are in [`docs/savings.md`](../docs/savings.md).

### Errors

The protocol layer does not throw. Every request returns `Outcome<T>` with an error class:

| Class | Meaning | Closes the connection |
|---|---|---|
| `Transport` | timeout, connection lost | yes |
| `Protocol` | malformed reply | yes |
| `Semantic` | the unit answered with an exception code, or a value out of range | no |
| `Busy` | a second request while one is in flight | no |

Exceptions are for programming errors and for the gRPC thread, where the one catch logs the error and stops the feed instead of terminating the process. The exit codes of the program are in the [root README](../README.md#running-the-parts).

## Conventions

- **Naming** is enforced by clang-tidy (`readability-identifier-naming`): types, enum constants and constants in `PascalCase`; functions, variables, parameters and public fields in `camelBack`; private and protected members in `camelBack_`; namespaces in `lower_case`. The check needs a configured build, so it runs as a pre-push hook; run it by hand with `scripts/check_naming.sh`.
- **Formatting:** clang-format for C++ (version pinned in `requirements.txt` and `.pre-commit-config.yaml`), black with line length 120 for Python. `pre-commit install` sets up the hooks; `pre-commit run --all-files` runs them by hand.
- **Includes:** a library exposes its own directory only, and headers are included by file name (`#include "decision.h"`).
- **Logging:** one `logging::Logger` per component and subcomponent. Errors always also go to stderr. gRPC's own messages are silenced (`GRPC_VERBOSITY=ERROR`) unless you set the variable yourself. The line format is in the [root README](../README.md#configuration).
- **Configuration:** every key is required, unit suffixes are part of the key names, unknown keys are errors, and a bad file is rejected with one message per problem, named by YAML path (for example `devices.abatement.poll_ms: must be from 20 to 60000`).
