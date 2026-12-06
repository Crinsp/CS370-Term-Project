#!/usr/bin/env bash
# End-to-end pipeline test (#33): fake sensords -> hub -> store -> read back.
# Runs the real binaries for about 20s in a temp CS370_RUN_DIR/CS370_DATA_DIR,
# kills and restarts the store (crash recovery) and the hub (seq gap from
# sensord's no-buffer drop) partway through, then checks the resulting log
# with scripts/e2e_check.py. No supervisor involved: it's still a stub
# (src/supervisor/main.c), so this script does the start/stop/restart itself.
# Usage: scripts/e2e.sh
set -euo pipefail

repo="$(cd "$(dirname "$0")/.." && pwd)"
build="$repo/build"

make -C "$repo" "$build/store" "$build/hub" "$build/sensord" >&2

run_dir="$(mktemp -d)"
data_dir="$(mktemp -d)"
log_dir="$(mktemp -d)"
export CS370_RUN_DIR="$run_dir"
export CS370_DATA_DIR="$data_dir"
export CS370_FAKE_SENSORS=1 # fake but labeled: every record carries the FAKE flag (CLAUDE.md)

store_pid=""
hub_pid=""
dht_pid=""
light_pid=""
failed=0

cleanup() {
    for pid in "$store_pid" "$hub_pid" "$dht_pid" "$light_pid"; do
        [ -n "$pid" ] || continue
        kill -0 "$pid" 2>/dev/null && kill -TERM "$pid" 2>/dev/null
        true
    done
    for pid in "$store_pid" "$hub_pid" "$dht_pid" "$light_pid"; do
        [ -n "$pid" ] || continue
        wait "$pid" 2>/dev/null || true
    done
    if [ "$failed" -ne 0 ]; then
        echo "e2e: FAILED, logs and data left at: $log_dir  $data_dir" >&2
    else
        rm -rf "$run_dir" "$data_dir" "$log_dir"
    fi
}
trap cleanup EXIT

start_store() { "$build/store" >"$log_dir/store.$1.log" 2>&1 & store_pid=$!; }
start_hub()   { "$build/hub"   >"$log_dir/hub.$1.log"   2>&1 & hub_pid=$!; }

# wait_exit0 pid name: waits for pid, fails the run if its exit status isn't 0.
wait_exit0() {
    local pid="$1" name="$2" status=0
    wait "$pid" || status=$?
    if [ "$status" -ne 0 ]; then
        echo "e2e: $name (pid $pid) exited $status, expected 0" >&2
        failed=1
    fi
}

echo "e2e: starting store, hub, sensord dht, sensord light (fake, $run_dir)" >&2
start_store 1
start_hub 1
"$build/sensord" dht   >"$log_dir/sensord-dht.log"   2>&1 & dht_pid=$!
"$build/sensord" light >"$log_dir/sensord-light.log" 2>&1 & light_pid=$!

sleep 5

echo "e2e: kill -9 store, expect crash recovery on restart" >&2
kill -9 "$store_pid" || true
wait "$store_pid" 2>/dev/null || true
sleep 2
start_store 2

sleep 5

echo "e2e: SIGTERM hub, expect sensord drops + a seq gap on restart" >&2
kill -TERM "$hub_pid" || true
wait_exit0 "$hub_pid" hub
sleep 2
start_hub 2

sleep 6

echo "e2e: stopping everything" >&2
kill -TERM "$dht_pid" "$light_pid" "$hub_pid" "$store_pid" || true
wait_exit0 "$dht_pid" "sensord dht"
wait_exit0 "$light_pid" "sensord light"
wait_exit0 "$hub_pid" "hub (second)"
wait_exit0 "$store_pid" "store (second)"
dht_pid="" light_pid="" hub_pid="" store_pid="" # already waited; cleanup trap must not wait again

if [ "$failed" -ne 0 ]; then
    exit 1
fi

echo "e2e: checking the log in $data_dir" >&2
python3 "$repo/scripts/e2e_check.py" --dir "$data_dir" || failed=1

if [ "$failed" -ne 0 ]; then
    exit 1
fi
echo "e2e: OK" >&2
