# Coupler

A simplified subfab gateway prototype, for presentation and educational purposes only.

## Overview

The prototype consists of three processes:

| Process | Language | Role |
|---|---|---|
| `coupler` | C++20 | Main program (gateway / control logic). gRPC client of `fab_sim`, gRPC server for `subfab_sim` |
| `fab_sim` | Python | Simulation service, gRPC server for `coupler` |
| `subfab_sim` | Python | Simulation service, gRPC client of `coupler`; also uses Modbus TCP |

All processes are configured with YAML files in `config/` (`coupler.yaml`, `fab_sim.yaml`, `subfab_sim.yaml`). The gRPC interfaces are defined once in `proto/` and used to generate both the C++ and the Python code.

> **Status:** early skeleton. The build, the test setup and the code generation work; the processes themselves are not implemented yet.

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

simulation/generate_proto.sh     # Python stubs, written to simulation/.proto-gen/ (not tracked by git)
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

Not available yet. This section will describe how to start the three processes.

## Project layout

```
conan/profiles/   Conan profile (GCC 13, C++20)
config/           YAML configuration, one file per process
proto/            gRPC / protobuf interface definitions
scripts/          setup.sh
simulation/       Python services (fab_sim, subfab_sim) and stub generation
src/              C++ sources of the coupler
tests/            GoogleTest unit tests for the C++ code
conan.lock        Locked versions of all C++ dependencies
conanfile.py      C++ dependencies
requirements.txt  Python dependencies (including CMake and Conan)
```

## License

For educational use only. See [LICENSE](LICENSE).
