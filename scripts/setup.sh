#!/usr/bin/env bash
# Sets up the project: Python venv, Conan dependencies, C++ build and tests, Python gRPC stubs.
# Usage: scripts/setup.sh [release|debug] [--compiler <cxx>]    (default: release)
# --compiler is passed to scripts/detect_profile.sh (e.g. --compiler g++-14).
set -euo pipefail

preset_suffix=release
build_type=Release
compiler_args=()
while [ $# -gt 0 ]; do
  case "$1" in
    release) preset_suffix=release; build_type=Release; shift ;;
    debug)   preset_suffix=debug;   build_type=Debug;   shift ;;
    --compiler)
      [ $# -ge 2 ] || { echo "error: --compiler needs an argument (the C++ compiler, e.g. g++-14)" >&2; exit 2; }
      compiler_args=(--compiler "$2"); shift 2 ;;
    *) echo "usage: $0 [release|debug] [--compiler <cxx>]" >&2; exit 2 ;;
  esac
done

# No matter where setup.sh was called from, go to parent directory
cd "$(dirname "${BASH_SOURCE[0]}")/.."

# Tool availability check (the C++ compiler is detected by detect_profile.sh below)
for tool in make python3; do
  command -v "$tool" >/dev/null || { echo "error: '$tool' not found in PATH" >&2; exit 1; }
done
python3 -c 'import sys; sys.exit(sys.version_info < (3, 10))' \
  || { echo "error: Python 3.10 or later is required" >&2; exit 1; }

# Check and create if not present: Python venv
[ -d .venv ] || python3 -m venv .venv
source .venv/bin/activate
pip install -r requirements.txt

# Keep Conan's cache inside the project, never in ~/.conan2.
export CONAN_HOME="$PWD/.conan2"

# Detect a suitable compiler and write the Conan profile it is based on.
scripts/detect_profile.sh "${compiler_args[@]+"${compiler_args[@]}"}"

# Host libraries use the requested build type; build tools always use Release.
conan install . -pr:a build/conan-profile \
  -s:h build_type="$build_type" -s:b build_type=Release \
  --lockfile=conan.lock --build=missing

cmake --preset "conan-$preset_suffix"
cmake --build --preset "conan-$preset_suffix"
ctest --preset "conan-$preset_suffix"

# Python side of proto code generation
scripts/generate_proto_py.sh

echo "Setup finished ($build_type). Build output: build/$build_type/"
