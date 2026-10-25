#!/usr/bin/env bash
# Sets up the project: Python venv, Conan dependencies, C++ build and tests, Python gRPC stubs.
# Usage: scripts/setup.sh [release|debug]    (default: release)
set -euo pipefail

case "${1:-release}" in
  release) preset_suffix=release; build_type=Release ;;
  debug)   preset_suffix=debug;   build_type=Debug ;;
  *) echo "usage: $0 [release|debug]" >&2; exit 2 ;;
esac

# No matter where setup.sh was called from, go to parent directory (/simulation)
cd "$(dirname "${BASH_SOURCE[0]}")/.."

# Tool availability check
for tool in gcc-13 g++-13 make python3; do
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

# Host libraries use the requested build type; build tools always use Release.
conan install . -pr:a conan/profiles/linux-gcc13 \
  -s:h build_type="$build_type" -s:b build_type=Release \
  --lockfile=conan.lock --build=missing

cmake --preset "conan-$preset_suffix"
cmake --build --preset "conan-$preset_suffix"
ctest --preset "conan-$preset_suffix"

# Python side of proto code generation
simulation/generate_proto.sh

echo "Setup finished ($build_type). Build output: build/$build_type/"
