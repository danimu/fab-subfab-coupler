#!/usr/bin/env bash
# demo.sh - the closed loop as one command: starts the tool simulator (fab), the abatement unit
# simulator (demo timings) and the coupler, and stops all three on Ctrl-C.
#
# Usage: scripts/demo.sh [fab.yaml] [subfab.yaml] [coupler.yaml]
#
# The coupler gets SIGINT first, so it can release the device's lease (claim = 0) while the unit
# is still up; then the simulators are stopped. The three logs share the console; every line says
# which component wrote it (FabSim / SubfabSim / Coupler).
set -u
cd "$(dirname "$0")/.."

fabConfig=${1:-config/fab_sim.yaml}
subfabConfig=${2:-config/subfab_sim_demo.yaml}
couplerConfig=${3:-config/coupler.yaml}
couplerBin=build/Release/src/coupler

if [ ! -x "$couplerBin" ]; then
    echo "no coupler at $couplerBin - run scripts/setup.sh first" >&2
    exit 1
fi
[ -d .venv ] && source .venv/bin/activate

fabPid=""
subfabPid=""
couplerPid=""

stopAll() {
    trap - INT TERM
    [ -n "$couplerPid" ] && kill -INT "$couplerPid" 2>/dev/null
    sleep 1  # let the coupler release the claim and exit
    [ -n "$fabPid" ] && kill "$fabPid" 2>/dev/null
    [ -n "$subfabPid" ] && kill "$subfabPid" 2>/dev/null
    wait 2>/dev/null
    exit 0
}
trap stopAll INT TERM

python3 simulation/fab.py "$fabConfig" &
fabPid=$!
python3 simulation/subfab.py "$subfabConfig" &
subfabPid=$!
sleep 2  # let both links come up before the coupler connects

"$couplerBin" "$couplerConfig" &
couplerPid=$!

wait "$couplerPid"
status=$?
kill "$fabPid" "$subfabPid" 2>/dev/null
exit "$status"
