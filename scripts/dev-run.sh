#!/usr/bin/env bash
# Starts the C pipeline (store, rollup, hub, sensord dht, sensord light) in
# one terminal instead of several, for local/dev testing off the Pi -- this
# is a dev convenience only, not the real supervisor (src/supervisor/, not
# yet implemented) and not how the Pi runs in production (systemd units via
# scripts/install-units.sh).
#
# Usage: scripts/dev-run.sh [run-dir]   (default: /tmp/cs370-dev)
#
# Each child's own stderr goes to <run-dir>/logs/<name>.log instead of this
# terminal, so the terminal stays readable. Ctrl+C here stops every child.
#
# If CS370_DASHBOARD_PASSWORD is already set in the environment and .venv
# exists, the dashboard is started too (CS370_RUN_DIR pointed at the same
# run dir), so the whole thing can come up from one command and one
# terminal. Otherwise the script prints the one command to start it
# yourself in a second terminal, since a password should not be silently
# assumed.
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
run_dir="${1:-/tmp/cs370-dev}"
logs="$run_dir/logs"

mkdir -p "$logs"
chmod 700 "$run_dir"
export CS370_RUN_DIR="$run_dir"
# Isolated by default so dev/test runs never mix fake records or test
# profiles into the real persistent data; set CS370_DATA_DIR yourself first
# to point this at your real data on purpose.
export CS370_DATA_DIR="${CS370_DATA_DIR:-$run_dir/data}"
mkdir -p "$CS370_DATA_DIR"
echo "dev-run: data dir is $CS370_DATA_DIR"

echo "dev-run: building..."
make -C "$repo" all >"$logs/build.log" 2>&1 || {
    echo "dev-run: build failed, see $logs/build.log" >&2
    exit 1
}

pids=()
names=()

start() {
    local name="$1"
    shift
    "$@" >"$logs/$name.log" 2>&1 &
    pids+=("$!")
    names+=("$name")
    echo "dev-run: started $name (pid $!), log: $logs/$name.log"
}

stopping=0
stop_all() {
    [ "$stopping" = 1 ] && return
    stopping=1
    echo
    echo "dev-run: stopping..."
    for pid in "${pids[@]}"; do
        kill "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    echo "dev-run: stopped."
}
trap stop_all EXIT INT TERM

# Store first, so the hub's first connect attempt succeeds right away
# instead of waiting out the backoff.
start store "$repo/build/store"
sleep 0.2
start rollup "$repo/build/rollup"
start hub "$repo/build/hub"
sleep 0.2
start sensord-dht "$repo/build/sensord" dht
start sensord-light "$repo/build/sensord" light

echo
echo "dev-run: run dir is $run_dir (export CS370_RUN_DIR=$run_dir to point a dashboard or another tool at it)"

if [ -n "${CS370_DASHBOARD_PASSWORD:-}" ] && [ -x "$repo/.venv/bin/python" ]; then
    start dashboard "$repo/.venv/bin/python" -m dashboard
else
    echo "dev-run: dashboard not started -- CS370_DASHBOARD_PASSWORD not set or .venv missing."
    echo "dev-run: in another terminal:"
    echo "  export CS370_RUN_DIR=$run_dir"
    echo "  source $repo/.venv/bin/activate"
    echo "  CS370_DASHBOARD_PASSWORD=yourpassword python -m dashboard"
fi

echo
echo "dev-run: everything above is running. Ctrl+C here stops it all."
wait
