# Coupler

A simplified subfab gateway prototype, for presentation and educational purposes only.

## Overview

The prototype consists of three processes:

| Process | Language | Role |
|---|---|---|
| `fab_sim` | Python | Simulated process tool. Runs on its own (job queue, two parallel chambers). Serves the EDA-like gRPC interface (link A) |
| `subfab_sim` | Python | Simulated abatement unit. Runs on its own (default state FULL). Serves Modbus TCP (link B) and publishes the interlock signal to `fab_sim` (link C) |
| `coupler` | C++20 | Supervisory loop. Client of both simulators: it reads the tool state over EDA and, in the end, requests saving modes from the abatement unit over Modbus |

The simulators need no coupler. The coupler is attached in three steps: first it only connects, then it only reads (observe), then it also sends requests (control).

Each process has its own YAML file in `config/` (`fab_sim.yaml`, `subfab_sim.yaml`, `coupler.yaml`) and no other settings: the only command-line input is an optional path to that file. The gRPC interface is defined once in `proto/` and used to generate both the C++ and the Python code. The design is described in [`.docs/loop-lab-architecture.md`](.docs/loop-lab-architecture.md).

> **Status:** early stage. The build, the tests and the code generation work, and all three processes run together. The coupler is in its observe stage: it follows the tool over the EDA feed (sessions, plan, report stream, resync) and polls the abatement unit over Modbus, read-only, and logs both. It never sends requests yet. HSMS/GEM (stage 2) and the control stage are not implemented.

## Requirements

- Linux on x86-64
- GCC 13 (`gcc-13` and `g++-13` must be on the `PATH`) and `make`
- Python 3.10 or later with the `venv` module
- Internet access and free disk space for the dependencies (see [Disk space](#disk-space))

CMake and Conan are installed into the project's virtual environment. All C++ dependencies (gRPC, protobuf, yaml-cpp, GoogleTest) are installed by Conan into the project folder (`.conan2/`). Nothing is written to `~/.conan2` or installed system-wide.

## Setup and build

Run from the repository root:

```shell
scripts/setup.sh            # Release build
scripts/setup.sh debug      # Debug build
```

The script creates the virtual environment (`.venv/`), installs the pinned Python packages, installs the C++ dependencies with Conan (using `conan.lock`), builds the project, runs the tests and generates the Python gRPC stubs. The build output is written to `build/Release/` or `build/Debug/`.

Binaries for gRPC, protobuf, abseil and GoogleTest are not available from Conan Center for this configuration, so the first run compiles them from source. This takes a long time; later runs reuse the cache.

### Working in the shell or an IDE

After the script has run, activate the environment in every new shell. `CONAN_HOME` must point to the project's cache, otherwise Conan uses `~/.conan2`:

```shell
source .venv/bin/activate
export CONAN_HOME="$PWD/.conan2"

cmake --build --preset conan-release
ctest --preset conan-release
```

Use `conan-debug` instead of `conan-release` after a Debug setup. IDEs such as CLion can use these presets directly.

### Individual steps

What `scripts/setup.sh` does, for reference:

```shell
python3 -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
export CONAN_HOME="$PWD/.conan2"

# for a Debug build use: -s:h build_type=Debug
conan install . -pr:a conan/profiles/linux-gcc13 -s:h build_type=Release -s:b build_type=Release \
      --lockfile=conan.lock --build=missing

cmake --preset conan-release
cmake --build --preset conan-release
ctest --preset conan-release

scripts/generate_proto_py.sh     # Python stubs, written to simulation/.proto-gen/ (not tracked by git)
```

The host libraries use the requested build type; the build tools always stay in Release mode.

### Disk space

Conan keeps its temporary build trees next to the finished packages, and they take most of the space.

After a successful build, the build trees can be removed (with `CONAN_HOME` set, otherwise you clean the wrong cache):

```shell
export CONAN_HOME="$PWD/.conan2"
conan cache clean "*" --build
```

This keeps the installed packages, so presets and later builds keep working. If Conan needs to rebuild a package, it will compile it from source again.

## Running

The simulators run on their own. Activate the environment first (`source .venv/bin/activate`) and generate the Python stubs once (`scripts/setup.sh` does this, or run `scripts/generate_proto_py.sh`).

```shell
# fab_sim: EDA gRPC server on :50051
python simulation/fab.py                              # config/fab_sim.yaml

# subfab_sim: Modbus TCP server on :5020, control plane on :7020
python simulation/subfab.py                           # config/subfab_sim.yaml (realistic timings)
python simulation/subfab.py config/subfab_sim_demo.yaml   # same unit, whole-second timings

# coupler, observe stage: EDA feed from the tool, Modbus polling of the abatement unit (read-only)
build/Release/src/coupler                             # config/coupler.yaml; stop with Ctrl-C
```

Each program takes one optional argument: the path of its YAML file. There are no other program arguments; every setting lives in the file, and unit suffixes are part of the key names (`poll_ms`, `duration_s`). A file that is incomplete or wrong is rejected at start-up with one message per problem, named by YAML path (for example `devices.abatement.poll_ms: must be from 20 to 60000`). Scenarios such as "demo" and "realistic" are separate files, not built-in names.

## Project layout

```
.clang-format, .clang-tidy, .pre-commit-config.yaml   formatting, naming rules, hooks
conan/profiles/   Conan profile (GCC 13, C++20)
config/           YAML configuration: coupler.yaml, fab_sim.yaml, subfab_sim.yaml, subfab_sim_demo.yaml
proto/            gRPC / protobuf interface definitions
scripts/          setup.sh, generate_proto_py.sh, check_naming.sh (clang-tidy naming check)
simulation/       Python simulators: fab.py (+ eda_server.py), subfab.py, simconfig.py (YAML validation)
src/main.cpp      Coupler entry point and wiring
src/config/       settings.h (plain structs) and the YAML loader (the only yaml-cpp user); depends on nothing of ours
src/core/         The coupler's unified model and ports (tool events, ToolFeed); later stores, forecast, decision
src/protocol/     Wire formats only: modbus/ (MBAP framer, codec, async client); later hsms/
src/link/         Sessions and mapping between a partner and core: tool/ (EDA client), subfab/ (abatement poller, register map)
src/utils/        Shared helpers (logging)
tests/            GoogleTest unit tests, mirroring the layout of src/
conan.lock        Locked versions of all C++ dependencies
conanfile.py      C++ dependencies
requirements.txt  Python dependencies (including CMake and Conan)
```

## License

For educational use only. See [LICENSE](LICENSE).

## Logging

All three processes write the same line format, so their logs can be merged with `sort`:

```
Mon DD HH:MM:SS.uuuuuu Component   : LEVEL  : subcomponent: text key=value
```

The component is `Coupler`, `FabSim`, `SubfabSim` or `TestRunner`; the subcomponent is the object or function that logs. Every config has a `log` section: `level` (`error`, `warning`, `info`, `debug`) and `file` (empty = console; errors always also go to stderr on the console). The subfab config adds `verbose_requests` (log every Modbus request). gRPC's own messages are silenced (`GRPC_VERBOSITY=ERROR`) unless you set the variable yourself.

## Formatting and naming

The pre-commit hooks (installed with `pre-commit install`; `pre-commit run --all-files` runs them by hand) format C++ with clang-format (the version is pinned in `requirements.txt` and `.pre-commit-config.yaml`), Python with black (line length 120), remove unused Python imports (ruff, rule F401) and check YAML, merge-conflict markers, large files, private keys, end-of-file and trailing whitespace.

Naming is not a formatting question, so it is enforced by clang-tidy (`.clang-tidy`, check `readability-identifier-naming`): types, enum constants and constants in `PascalCase`; functions, methods, variables, parameters and public fields in `camelBack`; private and protected members in `camelBack_` with a trailing underscore; namespaces in `lower_case`. The check needs a configured build (`build/Release/compile_commands.json`), so it runs as a pre-push hook; run it by hand with `scripts/check_naming.sh`.
