#!/usr/bin/env bash
# Checks the naming rules of .clang-tidy (readability-identifier-naming) on src/ and tests/.
# Needs a configured build (compile_commands.json) and clang-tidy; used by the pre-push hook.
# Usage: scripts/check_naming.sh [build-dir]   (default: build/Release)
set -euo pipefail
cd "$(dirname "$0")/.."
build="${1:-build/Release}"
if [ ! -f "$build/compile_commands.json" ]; then
    echo "check_naming: $build/compile_commands.json is missing - configure the build first (see README)" >&2
    exit 2
fi
tool="$(command -v run-clang-tidy-18 || command -v run-clang-tidy || true)"
if [ -z "$tool" ]; then
    echo "check_naming: run-clang-tidy not found (install clang-tidy)" >&2
    exit 2
fi
if ! output="$("$tool" -p "$build" -quiet '(src|tests)/.*\.cpp$' 2>&1)"; then
    echo "$output" | grep -E "warning:|error:|note:" || echo "$output"
    exit 1
fi
if echo "$output" | grep -q "warning:\|error:"; then
    echo "$output" | grep -E "warning:|error:"
    exit 1
fi
