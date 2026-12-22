# Tests

Two layers with different jobs. The [root README](../README.md) explains how to build the project.

| Layer | Tool | What it proves | Where |
|---|---|---|---|
| Unit | GoogleTest, `ctest` | One piece of logic is right, with no sockets, threads or sleeps | `tests/core`, `tests/protocol`, `tests/link` (mirrors `src/`) |
| Integration | pytest | The real binaries and the simulators work together, seen from outside | `tests/integration` |

## Running

```shell
source .venv/bin/activate
export CONAN_HOME="$PWD/.conan2"

ctest --preset conan-release        # C++ unit tests (49)
pytest                              # integration tests; needs build/Release/src/coupler
pytest -m "not slow"                # skip the long ones (there are none yet)
```

`scripts/setup.sh` runs `ctest` as well. `pytest` is configured in `pytest.ini` (`testpaths = tests/integration`) and stops early with a clear message if the *coupler* binary is missing.

## Unit tests

The pure core makes most of them simple: time is an argument, so a test moves it by hand.

| File | Covers |
|---|---|
| `core/decision_test.cpp` | each guard of `decide()` and its reason, level choice by gap length, the wake-ahead rule |
| `core/tool_state_test.cpp` | the event store: snapshots, gas on and off, job lifecycle, hold timing, anomaly detection |
| `protocol/modbus/` | MBAP framing of split and glued frames, request and reply encoding, the client against a loopback server (timeouts, exceptions) |
| `link/subfab/abatement_status_test.cpp` | decoding the input registers into a `Status` |

**Not covered yet:** the `DeviceController` state machine (claim, retry, error streak), the configuration loader's error messages, the forecast, the idle-hint tracker and the error paths of the `Poller`. The controller is the most valuable gap to close: a table of (status, requested level, time) → writes tests it completely and needs no sockets.

## Integration tests

`harness.py` starts the *process tool* simulator, the *abatement unit* simulator and the *coupler* on free ports. Each gets its own YAML file, which is the shipped file plus the test's overrides, so a test changes only what it needs and the shipped files are exercised too.

- `Scenario(fab=..., subfab=..., coupler=...)` merges the overrides into `fab_sim.yaml`, `subfab_sim_demo.yaml` and `coupler.yaml`.
- `ProcessWrapper` reads a process's output on its own thread. `wait_for(regex, timeout, after=mark)` waits for a log line, and `mark()` makes "after this point" explicit, so an old line cannot satisfy a new expectation.
- `Scenario.subfab_ctl(op=...)` talks to the control plane of the *abatement unit* simulator. A test can therefore check the **ground truth on the other side** (the unit's own status) instead of taking the *coupler*'s word for it, and it can inject faults.
- `conftest.py` stops everything in reverse start order (the *coupler* first, so it can release its claim). It also saves and prints the merged log of every test, which is the first thing to read when one fails.

| Test | Checks |
|---|---|
| `test_smoke.py` | starts in the order of `demo.sh`; feed up, claim verified; SIGINT gives exit code 0 and the documented shutdown lines; the *abatement unit* reports owner 0 and level FULL afterwards |
| `test_config.py` | a stray command-line argument is rejected with exit code 2 and a usage message |

The `slow` marker (in `pytest.ini`) is reserved for system tests that wait for real savings intervals, about 90 s each.
