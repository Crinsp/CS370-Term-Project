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
# With the atomic_write directory-fsync fix, the 10-cycle run on 2026-12-06
# advanced the counter every boot: ~63-66s/cycle end to end (RUN_SECONDS +
# boot + SETTLE_SECONDS + measure) with RUN_SECONDS fixed at 20s -- i.e.
# ~43-46s of boot+settle+measure overhead per cycle. RUN_SECONDS is now
# randomized between RUN_SECONDS_MIN and RUN_SECONDS_MAX (below), so worst
# case per cycle is ~46 + RUN_SECONDS_MAX = ~81s. 10 cycles needs 11 boots
# (first boot just cuts, no measurement yet) -- call it ~81*11 = ~891s
# worst case. 1800s is still ~2x that.
MAX_TOTAL_SECONDS=1800
# Randomized per-cycle wait before the next cut, picked fresh each boot
# (below). A fixed 20s is an exact multiple of both LIGHT_PERIOD_NS (0.5s)
# and DHT_PERIOD_NS (2s, src/sensord/main.c) so every cut would land at
# close to the same phase of the write cycle; #34 asks for "at random",
# not "every 20s". 5s floor keeps most boots past the point the store has
# created $DATA_DIR/boot_id; see the no-boot_id-yet skip below for the
# rare case it hasn't.
RUN_SECONDS_MIN=5
RUN_SECONDS_MAX=35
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
# CLOCK_MONOTONIC, same clock domain as records' mono_ns (src/common/record.h)
# and shared with the store process on this same boot -- unlike now_s(), not
# affected by systemd-timesyncd stepping the wall clock (this Pi has no RTC).
now_mono_ns() { python3 -c "import time; print(int(time.clock_gettime(time.CLOCK_MONOTONIC) * 1e9))"; }

stop_for_good() {
    # Disable AND mask: disable alone only removes the WantedBy link (no
    # start on the *next* boot); mask on top of that refuses to start it
    # even by hand or by another unit's dependency.
    touch "$DONE_FILE"
    systemctl disable --now cs370-durability.service 2>/dev/null || true
    systemctl mask cs370-durability.service 2>/dev/null || true
}

# atomic_write: temp file + fsync-of-that-one-fd + rename + fsync-of-the-
# directory. Deliberately not a whole-filesystem sync (which would also
# flush the store's own dirty pages and artificially erase the loss
# window this test measures) -- fsync on our own fd only guarantees the
# *data* is durable, not that the rename itself is. rename() just swaps a
# directory entry; on ext4 that's a metadata change that lives in the
# journal until the next periodic commit (or an explicit fsync of the
# directory) flushes it. Every call here is followed almost immediately
# by the unclean sysrq-b cut, with no sleep to let a periodic commit
# happen, so without fsyncing the directory fd the rename is lost on
# every single reboot -- cycle state silently reverts to "nothing
# pending" and the test loops at cycle 0 forever instead of advancing.
atomic_write() {
    local path="$1" content="$2" dir tmp
    dir="$(dirname "$path")"
    tmp="$(mktemp "$dir/.tmp.XXXXXX")"
    printf '%s' "$content" > "$tmp"
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_WRONLY)
os.fsync(fd)
os.close(fd)
" "$tmp"
    mv -f "$tmp" "$path"
    python3 -c "
import os, sys
fd = os.open(sys.argv[1], os.O_RDONLY)
os.fsync(fd)
os.close(fd)
" "$dir"
}

# Stop condition 1: sentinel, checked before anything else.
if [ -e "$DONE_FILE" ]; then
    echo "cs370-durability: DONE sentinel present, nothing to do"
    exit 0
fi

# cycle=N  pending_cut_ts=  pending_cut_mono_ns=  pending_boot_id=  pending_run_seconds=
cycle=0
pending_cut_ts=""
pending_cut_mono_ns=""
pending_boot_id=""
pending_run_seconds=""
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
    echo "cs370-durability: measuring cycle $cycle (boot_id=$pending_boot_id, cut at $pending_cut_ts / mono ${pending_cut_mono_ns}ns, waited ${pending_run_seconds}s)"
    sleep "$SETTLE_SECONDS"
    result="$(python3 "$REPO/scripts/durability_measure.py" \
        --dir "$DATA_DIR" --boot-id "$pending_boot_id" --cut-mono-ns "$pending_cut_mono_ns")"
    echo "cs370-durability: cycle $cycle result: $result"

    # Rewrite the whole file through atomic_write (not a plain `>>` append)
    # for the same reason the state file gets it: this line is followed
    # almost immediately by the unclean sysrq-b cut, and an unfsynced
    # append racing that cut can leave the just-extended tail of the file
    # as a hole that reads back as NUL bytes after the crash (confirmed on
    # the 2026-12-06 run -- cycle 0's row came back as all zero bytes).
    # Rewriting the full (small, <= CYCLES-line) file atomically each time
    # means a crash mid-write only ever loses the rename of a file nobody
    # has read yet, never corrupts a row already believed durable.
    new_row="$(printf '%s,%s,%s,%s,%s,%s' "$cycle" "$pending_boot_id" "$pending_cut_ts" "$pending_cut_mono_ns" "$pending_run_seconds" "$result")"
    if [ -f "$RESULTS_FILE" ]; then
        results_content="$(cat "$RESULTS_FILE")
$new_row"
    else
        results_content="cycle,boot_id,cut_ts,cut_mono_ns,run_seconds,loss_window_s,corrupt_count
$new_row"
    fi
    atomic_write "$RESULTS_FILE" "$results_content
"

    cycle=$((cycle + 1))
    pending_cut_ts=""
    pending_cut_mono_ns=""
    pending_boot_id=""
    pending_run_seconds=""
    atomic_write "$STATE_FILE" "cycle=$cycle
pending_cut_ts=$pending_cut_ts
pending_cut_mono_ns=$pending_cut_mono_ns
pending_boot_id=$pending_boot_id
pending_run_seconds=$pending_run_seconds
"

    if [ "$cycle" -ge "$CYCLES" ]; then
        echo "cs370-durability: $cycle/$CYCLES cycles done, stopping"
        stop_for_good
        exit 0
    fi
fi

RUN_SECONDS=$(( RUN_SECONDS_MIN + RANDOM % (RUN_SECONDS_MAX - RUN_SECONDS_MIN + 1) ))
echo "cs370-durability: cycle $cycle, letting the pipeline write for ${RUN_SECONDS}s before the next cut"
sleep "$RUN_SECONDS"

boot_id="$(cat "$DATA_DIR/boot_id" 2>/dev/null || true)"
if [ -z "$boot_id" ]; then
    echo "cs370-durability: no $DATA_DIR/boot_id yet (store hasn't started) -- skipping this boot, not counted as a cycle" >&2
    exit 0
fi

cut_ts="$(now_s)"
cut_mono_ns="$(now_mono_ns)"
atomic_write "$STATE_FILE" "cycle=$cycle
pending_cut_ts=$cut_ts
pending_cut_mono_ns=$cut_mono_ns
pending_boot_id=$boot_id
pending_run_seconds=$RUN_SECONDS
"

echo "cs370-durability: cutting now (boot_id=$boot_id, cut_ts=$cut_ts, cut_mono_ns=$cut_mono_ns)"
echo b > /proc/sysrq-trigger
# Should not return -- sysrq-b reboots immediately. If it somehow didn't,
# fail loudly rather than silently leaving pending state set with nothing
# having actually happened.
sleep 5
echo "cs370-durability: sysrq-trigger returned without rebooting, something is wrong" >&2
exit 1
