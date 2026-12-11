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

DEFAULT_RUN_DIR=/tmp/cs370-dev
STARTUP_STAGGER_S=0.2
STOP_TIMEOUT_S=5

repo="$(cd "$(dirname "$0")/.." && pwd)"
run_dir="${1:-$DEFAULT_RUN_DIR}"
logs="$run_dir/logs"

# -m: only a directory this mkdir actually creates gets the restricted
# mode. A plain chmod here would also apply to a pre-existing directory
# the caller passed in, such as /tmp or their home directory.
mkdir -p -m 700 "$run_dir"
mkdir -p "$logs"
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

# CLAUDE.md: fake/replayed data must be labeled everywhere it appears,
# including logs and demos. sensord and the store already flag these
# records (src/common/record.h's FAKE flag, carried through to status.json
# per source); this is the same notice for this script's own console
# output, since off the Pi this is the default, not a rare case.
echo "dev-run: off the Pi, sensord produces FAKE readings -- not real sensor data."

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

any_alive() {
    local pid
    for pid in "${pids[@]}"; do
        kill -0 "$pid" 2>/dev/null && return 0
    done
    return 1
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
    # A child that ignores or hangs on SIGTERM would otherwise hang this
    # forever (the final wait is unbounded) -- give it STOP_TIMEOUT_S, then
    # force it.
    local deadline=$((SECONDS + STOP_TIMEOUT_S))
    while any_alive && [ "$SECONDS" -lt "$deadline" ]; do
        sleep 0.2
    done
    for pid in "${pids[@]}"; do
        kill -KILL "$pid" 2>/dev/null || true
    done
    wait 2>/dev/null || true
    echo "dev-run: stopped."
}
trap stop_all EXIT INT TERM

# Store first, so the hub's first connect attempt succeeds right away
# instead of waiting out the backoff. This sleep is ordering, not a
# readiness check -- the post-start liveness check below is what actually
# confirms each one is still up.
start store "$repo/build/store"
sleep "$STARTUP_STAGGER_S"
start rollup "$repo/build/rollup"
start hub "$repo/build/hub"
sleep "$STARTUP_STAGGER_S"
start sensord-dht "$repo/build/sensord" dht
start sensord-light "$repo/build/sensord" light

echo
echo "dev-run: run dir is $run_dir (export CS370_RUN_DIR=$run_dir to point a dashboard or another tool at it)"

# A real env file, the same role as the Pi's ~/.config/cs370/dashboard.env
# (deploy.sh), so the in-app password-change page (issue #96) has
# something real to rewrite instead of permanently refusing with "wasn't
# told which file holds it". A previous run (or a password changed
# through the page itself) left this file behind -- reuse its password
# rather than silently going back to whatever is in the environment now.
#
# Read as a plain unquoted line, matching exactly how dashboard/auth.py's
# write_password() writes it (CS370_DASHBOARD_PASSWORD=<new>, no quoting
# or escaping) and what new_password_problem() already forbids in a
# changed password (quotes, backslashes, control characters, leading or
# trailing whitespace) -- so this round-trips correctly for any password
# that could ever reach the file through the page. The one password that
# rule never checks is the very first one, written below straight from
# whatever the caller exported; an unusual choice there (for example
# containing "#", which a real systemd EnvironmentFile treats as a
# comment on the Pi, though this script does not use systemd to load it)
# is on the caller, the same as typing it into the page's own fields.
dash_env="$run_dir/dashboard.env"
dash_env_password=""
if [ -f "$dash_env" ]; then
    dash_env_password="$(sed -n 's/^CS370_DASHBOARD_PASSWORD=//p' "$dash_env" | tail -1)"
fi
if [ -n "$dash_env_password" ]; then
    if [ -n "${CS370_DASHBOARD_PASSWORD:-}" ] && [ "$dash_env_password" != "$CS370_DASHBOARD_PASSWORD" ]; then
        echo "dev-run: using the password already saved in $dash_env, not the one just exported" \
             "(change it through /password, or rm $dash_env to start over)."
    fi
    CS370_DASHBOARD_PASSWORD="$dash_env_password"
elif [ -n "${CS370_DASHBOARD_PASSWORD:-}" ]; then
    if [ -f "$dash_env" ]; then
        echo "dev-run: $dash_env exists but has no usable CS370_DASHBOARD_PASSWORD= line;" \
             "rewriting it from the environment." >&2
    fi
    (umask 077 && printf 'CS370_DASHBOARD_PASSWORD=%s\n' "$CS370_DASHBOARD_PASSWORD" >"$dash_env")
fi
export CS370_DASHBOARD_PASSWORD
export CS370_DASHBOARD_ENV_FILE="$dash_env"

if [ -z "${CS370_DASHBOARD_PASSWORD:-}" ]; then
    echo "dev-run: dashboard not started -- CS370_DASHBOARD_PASSWORD is not set."
    echo "dev-run: in another terminal:"
    echo "  export CS370_RUN_DIR=$run_dir"
    echo "  export CS370_DASHBOARD_ENV_FILE=$dash_env"
    echo "  source $repo/.venv/bin/activate"
    echo "  CS370_DASHBOARD_PASSWORD=yourpassword python -m dashboard"
elif [ ! -x "$repo/.venv/bin/python" ]; then
    echo "dev-run: dashboard not started -- $repo/.venv/bin/python not found. Set up .venv first."
else
    # dashboard is a package at the repo root (-m dashboard only resolves
    # with the repo root on sys.path), but this script is meant to be run
    # from any directory. PYTHONPATH, not cd, so the dashboard's own
    # CS370_RUN_DIR/CS370_DATA_DIR (already exported above) are unaffected.
    PYTHONPATH="$repo" start dashboard "$repo/.venv/bin/python" -m dashboard
    echo "dev-run: password changes made through /password are saved to $dash_env"
fi

sleep "$STARTUP_STAGGER_S"
startup_failed=0
for i in "${!pids[@]}"; do
    if ! kill -0 "${pids[$i]}" 2>/dev/null; then
        echo "dev-run: ${names[$i]} exited immediately, see $logs/${names[$i]}.log" >&2
        startup_failed=1
    fi
done
if [ "$startup_failed" = 1 ]; then
    exit 1
fi

echo
echo "dev-run: everything above is running. Ctrl+C here stops it all."
wait
