#!/usr/bin/env bash
# cs370 durability test (#34): runs once per boot via systemd
# (systemd/cs370-durability.service). Forces an unclean reboot via the
# kernel's sysrq trigger (no sync -- that's the point, it's the thing
# docs/DESIGN.md section 6 wants measured) once per cycle, then on the
# next boot measures the loss window and corrupt-record count for the
# cycle that just happened, via scripts/durability_measure.py.
#
# Three independent stop conditions, checked before anything else can
# trigger another reboot, so a bug in any one of them can only ever
# produce an extra harmless no-op boot -- never an extra reboot:
#   1. a DONE sentinel file
#   2. the cycle counter (durable: temp file, fsync, rename)
#   3. a wall-clock cap, independent of the counter
# Any unexpected error aborts via `set -e` before the reboot line at the
# bottom, so a bug here fails safe.
#
# State lives under $STATE_DIR, not in the repo: state (the counter and
# any pending measurement), results.csv (one row per finished cycle),
# started_at (for the wall-clock cap), DONE (the sentinel).
set -euo pipefail

CYCLES=10
MAX_TOTAL_SECONDS=$((2 * 60 * 60))  # generous: ~10 cycles * ~30s should take minutes, not hours
RUN_SECONDS=20                       # let the pipeline write before the next cut
SETTLE_SECONDS=5                     # let the store's recovery scan finish after boot

GERRITT_HOME="/home/gerritt"        # Pi-specific harness: same "as the gerritt user" convention as scripts/setup-pi.sh
REPO="$GERRITT_HOME/work/cs370-term-project"
DATA_DIR="$GERRITT_HOME/.local/share/cs370/data"
STATE_DIR="$GERRITT_HOME/cs370-durability-test"
STATE_FILE="$STATE_DIR/state"
STARTED_FILE="$STATE_DIR/started_at"
DONE_FILE="$STATE_DIR/DONE"
RESULTS_FILE="$STATE_DIR/results.csv"

mkdir -p "$STATE_DIR"

now_s() { date +%s; }

stop_for_good() {
    # Disable AND mask: disable alone only removes the WantedBy link (no
    # start on the *next* boot); mask on top of that refuses to start it
    # even by hand or by another unit's dependency.
    touch "$DONE_FILE"
    systemctl disable --now cs370-durability.service 2>/dev/null || true
    systemctl mask cs370-durability.service 2>/dev/null || true
}

# atomic_write: temp file + fsync-of-that-one-fd + rename. Deliberately
# not a whole-filesystem sync (which would also flush the store's own
# dirty pages and artificially erase the loss window this test measures)
# -- fsync on our own fd only guarantees durability for this one small
# bookkeeping file.
atomic_write() {
    local path="$1" content="$2" tmp
    tmp="$(mktemp "$(dirname "$path")/.tmp.XXXXXX")"
    printf '%s' "$content" > "$tmp"
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY)
os.fsync(fd)
os.close(fd)
" "$tmp"
    mv -f "$tmp" "$path"
}

# Stop condition 1: sentinel, checked before anything else.
if [ -e "$DONE_FILE" ]; then
    echo "cs370-durability: DONE sentinel present, nothing to do"
    exit 0
fi

# cycle=N  pending_cut_ts=  pending_boot_id=
cycle=0
pending_cut_ts=""
pending_boot_id=""
if [ -f "$STATE_FILE" ]; then
    # shellcheck disable=SC1090
    . "$STATE_FILE"
fi

# Stop condition 3: wall-clock cap, independent of the counter below.
if [ ! -f "$STARTED_FILE" ]; then
    atomic_write "$STARTED_FILE" "$(now_s)"
fi
started_at="$(cat "$STARTED_FILE")"
elapsed=$(( $(now_s) - started_at ))
if [ "$elapsed" -gt "$MAX_TOTAL_SECONDS" ]; then
    echo "cs370-durability: ${elapsed}s since start exceeds the ${MAX_TOTAL_SECONDS}s cap (cycle=$cycle), stopping" >&2
    stop_for_good
    exit 1
fi

# Stop condition 2: the cycle counter.
if [ "$cycle" -ge "$CYCLES" ]; then
    echo "cs370-durability: $cycle/$CYCLES cycles already done, stopping"
    stop_for_good
    exit 0
fi

# If a cut is pending, this boot is the one that follows it: measure,
# record, advance the counter, before considering another cut.
if [ -n "$pending_cut_ts" ]; then
    echo "cs370-durability: measuring cycle $cycle (boot_id=$pending_boot_id, cut at $pending_cut_ts)"
    sleep "$SETTLE_SECONDS"
    result="$(python3 "$REPO/scripts/durability_measure.py" \
        --dir "$DATA_DIR" --boot-id "$pending_boot_id" --cut-ts "$pending_cut_ts")"
    echo "cs370-durability: cycle $cycle result: $result"

    if [ ! -f "$RESULTS_FILE" ]; then
        atomic_write "$RESULTS_FILE" "cycle,boot_id,cut_ts,loss_window_s,corrupt_count
"
    fi
    printf '%s,%s,%s,%s\n' "$cycle" "$pending_boot_id" "$pending_cut_ts" "$result" >> "$RESULTS_FILE"

    cycle=$((cycle + 1))
    pending_cut_ts=""
    pending_boot_id=""
    atomic_write "$STATE_FILE" "cycle=$cycle
pending_cut_ts=$pending_cut_ts
pending_boot_id=$pending_boot_id
"

    if [ "$cycle" -ge "$CYCLES" ]; then
        echo "cs370-durability: $cycle/$CYCLES cycles done, stopping"
        stop_for_good
        exit 0
    fi
fi

echo "cs370-durability: cycle $cycle, letting the pipeline write for ${RUN_SECONDS}s before the next cut"
sleep "$RUN_SECONDS"

boot_id="$(cat "$DATA_DIR/boot_id" 2>/dev/null || true)"
if [ -z "$boot_id" ]; then
    echo "cs370-durability: no $DATA_DIR/boot_id yet (store hasn't started) -- skipping this boot, not counted as a cycle" >&2
    exit 0
fi

cut_ts="$(now_s)"
atomic_write "$STATE_FILE" "cycle=$cycle
pending_cut_ts=$cut_ts
pending_boot_id=$boot_id
"

echo "cs370-durability: cutting now (boot_id=$boot_id, cut_ts=$cut_ts)"
echo b > /proc/sysrq-trigger
# Should not return -- sysrq-b reboots immediately. If it somehow didn't,
# fail loudly rather than silently leaving pending state set with nothing
# having actually happened.
sleep 5
echo "cs370-durability: sysrq-trigger returned without rebooting, something is wrong" >&2
exit 1
