#!/usr/bin/env bash
# Detects a suitable C++ compiler and writes the Conan profile used by the
# build to build/conan-profile. Nothing outside the project is read or written.
#
# A compiler is suitable if it is GCC >= 13 or Clang >= 16 (full C++20).
# By default the newest suitable compiler found on the PATH wins, GCC before
# Clang. Use --compiler to pick one explicitly.
#
# Usage: scripts/detect_profile.sh [--compiler <cxx-compiler>]   e.g. g++-14
set -euo pipefail

repo_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
profile_path="$repo_dir/build/conan-profile"

min_gcc=13
min_clang=16

# Candidate compilers, best first (kept in sync with the versions Conan
# accepts; conan ~=2.33 knows gcc up to 16 and clang up to 21).
gcc_candidates=(g++-16 g++-15 g++-14 g++-13 g++)
clang_candidates=(clang++-21 clang++-20 clang++-19 clang++-18 clang++-17 clang++-16 clang++)

compiler_arg=""
while [ $# -gt 0 ]; do
  case "$1" in
    --compiler)
      [ $# -ge 2 ] || { echo "error: --compiler needs an argument (the C++ compiler, e.g. g++-14)" >&2; exit 1; }
      compiler_arg="$2"; shift 2 ;;
    *) echo "usage: $0 [--compiler <cxx-compiler>]" >&2; exit 1 ;;
  esac
done

# Echo the major version of a compiler, e.g. "13" for g++-13.2.0.
major_of() {
  local v
  v="$("$1" -dumpfullversion -dumpversion 2>/dev/null)" || v="$("$1" -dumpversion 2>/dev/null)" || return 1
  [ -n "$v" ] || return 1
  echo "${v%%.*}"
}

# Echo "<path> <major> <family>" for a compiler name, or nothing if the
# compiler is not on the PATH or its version cannot be determined.
resolve_cxx() {
  local cxx major
  cxx="$(command -v "$1" 2>/dev/null)" || return 0
  major="$(major_of "$cxx")" || return 0
  case "$cxx" in
    *clang*) echo "$cxx $major clang" ;;
    *)       echo "$cxx $major gcc" ;;
  esac
}

# Pick a compiler: <path> <major> <family>, or exit with an error.
pick_cxx() {
  local entry cxx major family min
  if [ -n "$compiler_arg" ]; then
    entry="$(resolve_cxx "$compiler_arg")"
    [ -n "$entry" ] || { echo "error: compiler '$compiler_arg' not found in PATH" >&2; exit 1; }
    read -r cxx major family <<<"$entry"
    min=$min_gcc; [ "$family" = clang ] && min=$min_clang
    [ "$major" -ge "$min" ] || {
      echo "error: $cxx is major $major, but $family needs $min or newer for full C++20" >&2; exit 1; }
    echo "$entry"
    return
  fi
  for cxx in "${gcc_candidates[@]}" "${clang_candidates[@]}"; do
    entry="$(resolve_cxx "$cxx")"
    [ -n "$entry" ] || continue
    read -r cxx major family <<<"$entry"
    min=$min_gcc; [ "$family" = clang ] && min=$min_clang
    [ "$major" -ge "$min" ] || continue
    echo "$entry"
    return
  done
  echo "error: no suitable C++ compiler found (need GCC $min_gcc+ or Clang $min_clang+ on the PATH)" >&2
  exit 1
}

cxx_entry="$(pick_cxx)"
read -r cxx cxx_major compiler_family <<<"$cxx_entry"

# The matching C compiler (gcc-14 for g++-14, clang-18 for clang++-18).
case "$(basename "$cxx")" in
  g++*)      cc_candidate="${cxx/g\+\+/gcc}" ;;
  clang++*)  cc_candidate="${cxx/clang++/clang}" ;;
  *)         cc_candidate="$cxx" ;;
esac
cc="$(command -v "$cc_candidate" 2>/dev/null || true)"

case "$(uname -m)" in
  x86_64)  arch=x86_64 ;;
  aarch64) arch=armv8 ;;
  *) echo "error: unsupported architecture '$(uname -m)' (x86-64 and arm64 are supported)" >&2; exit 1 ;;
esac

mkdir -p "$(dirname "$profile_path")"
{
  echo "[conf]"
  if [ -n "$cc" ]; then
    echo "tools.build:compiler_executables={\"c\": \"$cc\", \"cpp\": \"$cxx\"}"
  else
    echo "tools.build:compiler_executables={\"cpp\": \"$cxx\"}"
  fi
  echo ""
  echo "[settings]"
  echo "arch=$arch"
  echo "compiler=$compiler_family"
  echo "compiler.cppstd=20"
  echo "compiler.libcxx=libstdc++11"
  echo "compiler.version=$cxx_major"
  echo "os=Linux"
} >"$profile_path"

echo "Conan profile written to ${profile_path#$repo_dir/}"
echo "  C++ compiler: $cxx (major $cxx_major)"
[ -n "$cc" ] && echo "  C compiler:   $cc" || echo "  C compiler:   (default, no '$cc_candidate' found)"
echo "  Architecture: $arch"
