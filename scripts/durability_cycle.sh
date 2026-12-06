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
# produce an extra reboot on the next boot instead of running forever --
# never an unbounded run:
#   1. a DONE sentinel file
#   2. the cycle counter (durable: temp file, fsync, rename)
#   3. a boot-attempt cap, independent of the counter
# Any unexpected error aborts via `set -e` before cut_now(), so a bug
# here fails safe -- but still *reboots* (see cut_now() and the bounded
# boot_id wait below): a boot that can't produce a usable measurement
# still counts toward boot_attempt and still cuts power, so the run
# keeps moving forward every boot rather than silently stalling until a
# human notices and reboots it by hand.
#
# State lives under $STATE_DIR, not in the repo: state (both counters and
# any pending measurement), results.csv (one row per finished cycle),
# DONE (the sentinel).
#
# Every tunable and path below is CS370_DURABILITY_*-overridable (default
# unchanged) so this same script runs under tests/durability_cycle_test.sh
# without touching the real kernel sysrq trigger, the real store data
# directory, or waiting through real multi-second sleeps -- and so a
# partner's checkout at a different path or username needs nothing
# hardcoded here to begin with (REPO is self-located; DATA_DIR/STATE_DIR
# fall back to repo_home() below, not any one person's literal home
# directory, and NOT $HOME: cs370-durability.service is a *system* unit
# with no User=, so systemd never sets $HOME for it at all -- under
# `set -u` that is a loud, safe crash ("HOME: unbound variable"), but
# even if some systemd version did set it, it would be root's $HOME
# (/root), not the operator's -- silently pointing at the wrong
# directory instead of crashing. repo_home() resolves the actual owner
# of this checkout instead, which is correct whether this runs
# interactively (as that owner, $HOME already correct) or as root via
# the service (not using $HOME at all).
set -euo pipefail

CYCLES="${CS370_DURABILITY_CYCLES:-10}"
# Stop condition 3 used to be a wall-clock cap (elapsed since a recorded
# start time). This Pi has no RTC and systemd-timesyncd steps the wall
# clock during some boots (the evidence shows it directly: cycle 1's
# cut_ts in docs/evidence/2026-12-06-durability-10cycle-randomized-run.csv
# is about 215s *earlier* than cycle 0's, same direction a step would
# produce) -- a step could make a wall-clock elapsed() go negative or
# jump, so the cap could trip early or fail to trip at all. boot_attempt
# below counts actual boots instead, which a clock step can't perturb.
#
# 10 cycles needs 11 boots in the no-skips case (first boot just cuts, no
# measurement yet); budget for several "no boot_id yet" skips, and for
# unmeasurable cycles (which consume a boot_attempt and a cycle label but
# not a valid_cycle -- see the stop-condition-2 comment below), too. 40 is
# generous for any of these at the default CYCLES=10.
MAX_BOOT_ATTEMPTS="${CS370_DURABILITY_MAX_BOOT_ATTEMPTS:-40}"
# Randomized per-cycle wait before the next cut, picked fresh each boot
# (below). A fixed 20s is an exact multiple of both LIGHT_PERIOD_NS (0.5s)
# and DHT_PERIOD_NS (2s, src/sensord/main.c) so every cut would land at
# close to the same phase of the write cycle; #34 asks for "at random",
# not "every 20s". 5s floor keeps most boots past the point the store has
# created $DATA_DIR/boot_id; see the no-boot_id-yet skip below for the
# rare case it hasn't.
RUN_SECONDS_MIN="${CS370_DURABILITY_RUN_SECONDS_MIN:-5}"
RUN_SECONDS_MAX="${CS370_DURABILITY_RUN_SECONDS_MAX:-35}"
SETTLE_SECONDS="${CS370_DURABILITY_SETTLE_SECONDS:-5}"  # let the store's recovery scan finish after boot
# How long this boot waits for a fresh $DATA_DIR/boot_id before giving up
# on measuring it and cutting power anyway (see the wait loop below): a
# bounded 6*5=30s beyond the already-random RUN_SECONDS wait, not an
# unbounded one -- a boot where the store never starts must still end in
# a reboot, or the run stalls here until a human notices (#34 review).
BOOT_ID_WAIT_RETRIES="${CS370_DURABILITY_BOOT_ID_WAIT_RETRIES:-6}"
BOOT_ID_WAIT_DELAY_S="${CS370_DURABILITY_BOOT_ID_WAIT_DELAY_S:-5}"
# Written right before the real sysrq-trigger write, as a failsafe for the
# (never yet observed) case it doesn't actually reboot -- see the bottom of
# this script. Only overridden by tests, which point SYSRQ_TRIGGER at a
# plain file that obviously won't reboot anything, so they don't also need
# to sit through this real-use delay.
CUT_FAILSAFE_SLEEP_S="${CS370_DURABILITY_CUT_FAILSAFE_SLEEP_S:-5}"
SYSRQ_TRIGGER="${CS370_DURABILITY_SYSRQ_TRIGGER:-/proc/sysrq-trigger}"
# Read, never written: whether sysrq is enabled at all. 0 disables every
# sysrq function including the 'b' this script relies on; any other
# value (1 = all, or a bitmask of specific functions) is treated as
# "probably fine, proceed" -- this is a preflight sanity check, not a
# guarantee the 'b' bit specifically is set in some narrower bitmask.
SYSRQ_CONTROL="${CS370_DURABILITY_SYSRQ_CONTROL:-/proc/sys/kernel/sysrq}"

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# Home directory of whoever owns this checkout -- not $HOME, see the
# comment above set -euo pipefail. Only actually invoked (external
# `stat`/`getent` calls and all) when a path isn't already overridden:
# "${VAR:-$(repo_home)/...}" only evaluates the command substitution if
# VAR is unset or empty, same as any other ${VAR:-default}.
repo_home() { getent passwd "$(stat -c '%U' "$REPO")" | cut -d: -f6; }
DATA_DIR="${CS370_DATA_DIR:-$(repo_home)/.local/share/cs370/data}"  # same env var and default the store itself uses
STATE_DIR="${CS370_DURABILITY_STATE_DIR:-$(repo_home)/cs370-durability-test}"
STATE_FILE="$STATE_DIR/state"
DONE_FILE="$STATE_DIR/DONE"
RESULTS_FILE="$STATE_DIR/results.csv"

mkdir -p "$STATE_DIR"
chmod 755 "$STATE_DIR"  # traversable by others regardless of root's umask; see atomic_write's chmod for the files inside it

now_s() { date +%s; }
# CLOCK_MONOTONIC, same clock domain as records' mono_ns (src/common/record.h)
# and shared with the store process on this same boot -- unlike now_s(), not
# affected by systemd-timesyncd stepping the wall clock (this Pi has no RTC).
now_mono_ns() { python3 -c "import time; print(time.clock_gettime_ns(time.CLOCK_MONOTONIC))"; }

# fsync a regular file ($1, default) or a directory ($1 dir): bash has no
# builtin fsync. Used by atomic_write below for both the renamed-into-place
# tmp file's data and (separately) the directory entry the rename itself
# changes -- see atomic_write's own comment for why both are needed.
fsync_path() {
    local path="$1" kind="${2:-file}"
    python3 -c "
import os, sys
flag = os.O_RDONLY if sys.argv[2] == 'dir' else os.O_WRONLY
fd = os.open(sys.argv[1], flag)
os.fsync(fd)
os.close(fd)
" "$path" "$kind"
}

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
    # mktemp creates with mode 0600 regardless of umask (deliberately, for
    # a general-purpose temp file). This service runs as root (needs
    # /proc/sysrq-trigger), so without this chmod every file it writes --
    # state and results.csv alike -- is unreadable by anyone else,
    # including whoever (or whatever) wants to read the results back
    # after the run. Not a secret: just durability-test timestamps and
    # loss windows.
    chmod 644 "$tmp"
    printf '%s' "$content" > "$tmp"
    fsync_path "$tmp"
    mv -f "$tmp" "$path"
    fsync_path "$dir" dir
}

# Writes every field of $STATE_FILE from the globals currently in scope,
# in one atomic_write call. All three call sites below need the exact
# same set of fields (adding one, e.g. last_boot_id, used to mean editing
# three near-identical heredoc blocks in lockstep -- this is the one
# place that now needs it).
save_state() {
    atomic_write "$STATE_FILE" "cycle=$cycle
valid_cycles=$valid_cycles
boot_attempt=$boot_attempt
last_boot_id=$last_boot_id
pending_cut_ts=$pending_cut_ts
pending_cut_mono_ns=$pending_cut_mono_ns
pending_boot_id=$pending_boot_id
pending_run_seconds=$pending_run_seconds
"
}

# Cuts power now, for whatever reason the caller's $1 describes (used only
# in the log line). Two call sites need this: the normal measured cut
# below, and the give-up branch of the bounded boot_id wait further down
# -- that branch has no boot_id worth logging, but must still reboot
# rather than exit, or the run stalls on this boot until a human notices
# and reboots it by hand (#34 review: the old single-check version of
# that wait just exited 0 with nothing left to trigger another boot).
#
# abort_cut: the normal call site already saved pending_cut_ts et al.
# *before* calling cut_now (it has to: that state must be durable before
# the real cut, in case the cut succeeds). If cut_now then fails without
# actually rebooting -- sysrq disabled, the trigger write itself failing,
# or the failsafe sleep returning -- that pending state must not survive
# to the next real boot: left in place, that boot would measure its own
# fresh segments against a cut_mono_ns captured on a *different* boot's
# monotonic clock (CLOCK_MONOTONIC resets every boot), scoring a
# meaningless number as a valid cycle (#34 review -- a cut that never
# happened must never be scored as one, "bounded by MAX_BOOT_ATTEMPTS"
# is not the same claim as "correct").
abort_cut() {
    echo "cs370-durability: $1" >&2
    pending_cut_ts=""
    pending_cut_mono_ns=""
    pending_boot_id=""
    pending_run_seconds=""
    save_state
    exit 1
}

cut_now() {
    # Preflight: distinguish "sysrq is disabled system-wide" from whatever
    # generic I/O error the trigger write below would otherwise produce (a
    # plain `echo b > path` failure under `set -e` prints only bash's own
    # "path: Permission denied"-style message, with no hint of *why*).
    local sysrq_value
    sysrq_value="$(cat "$SYSRQ_CONTROL" 2>/dev/null || echo "unreadable")"
    if [ "$sysrq_value" = "0" ]; then
        abort_cut "$SYSRQ_CONTROL reads 0 (sysrq fully disabled) -- cannot cut power via $SYSRQ_TRIGGER this boot"
    fi

    echo "cs370-durability: cutting now ($1)"
    echo b > "$SYSRQ_TRIGGER" || abort_cut "write to $SYSRQ_TRIGGER failed"
    # Should not return -- sysrq-b reboots immediately. If it somehow
    # didn't, fail loudly rather than silently leaving pending state set
    # with nothing having actually happened. (Tests point SYSRQ_TRIGGER
    # at a plain file, which obviously "doesn't reboot" either -- they
    # override CUT_FAILSAFE_SLEEP_S to 0 so this is instant there, not a
    # real failure.)
    sleep "$CUT_FAILSAFE_SLEEP_S"
    abort_cut "sysrq-trigger returned without rebooting, something is wrong"
}

# Stop condition 1: sentinel, checked before anything else.
if [ -e "$DONE_FILE" ]; then
    echo "cs370-durability: DONE sentinel present, nothing to do"
    exit 0
fi

# cycle=N (attempt label, every pending cut gets the next one, measured or
# not) valid_cycles=N (successfully measured cycles -- gates stopping)
# boot_attempt=N  last_boot_id=N (highest $DATA_DIR/boot_id ever accepted
# as a real cut -- see the stale-boot_id check below)  pending_cut_ts=
# pending_cut_mono_ns=  pending_boot_id=  pending_run_seconds=
cycle=0
valid_cycles=0
boot_attempt=0
last_boot_id=0
pending_cut_ts=""
pending_cut_mono_ns=""
pending_boot_id=""
pending_run_seconds=""
if [ -f "$STATE_FILE" ]; then
    # shellcheck disable=SC1090
    . "$STATE_FILE"
fi

# Stop condition 3: boot-attempt cap, independent of the cycle counter
# below. Persisted immediately (own save_state call) so it reflects every
# boot that reached this point, even one that dies before cycle itself
# would advance.
boot_attempt=$((boot_attempt + 1))
save_state
if [ "$boot_attempt" -gt "$MAX_BOOT_ATTEMPTS" ]; then
    echo "cs370-durability: boot_attempt $boot_attempt exceeds the $MAX_BOOT_ATTEMPTS cap (valid_cycles=$valid_cycles), stopping" >&2
    stop_for_good
    exit 1
fi

# Stop condition 2: the *valid* cycle counter -- not the plain attempt
# counter. An unmeasurable cycle (durability_measure.py returned -1, no
# record found at all for that boot_id) still gets logged and a results.csv
# row, but must not count toward "done": the run's final "N/N cycles"
# claim would otherwise include boots that produced no measurement at all,
# indistinguishable from a real clean cycle in DESIGN.md's final tally.
if [ "$valid_cycles" -ge "$CYCLES" ]; then
    echo "cs370-durability: $valid_cycles/$CYCLES valid cycles done, stopping"
    stop_for_good
    exit 0
fi

# If a cut is pending, this boot is the one that follows it: measure,
# record, advance the counter(s), before considering another cut.
if [ -n "$pending_cut_ts" ]; then
    echo "cs370-durability: measuring cycle $cycle (boot_id=$pending_boot_id, cut at $pending_cut_ts / mono ${pending_cut_mono_ns}ns, waited ${pending_run_seconds}s)"
    sleep "$SETTLE_SECONDS"

    # Exit code, not pattern-matching the printed float, is what tells us
    # which case this was: 0 (measured), 2 (unmeasurable -- a real,
    # expected outcome, not an error), anything else (durability_measure.py
    # itself crashed, not one of its two documented outcomes). `set +e`
    # around just this call so we can branch on exit 2 without `set -e`
    # treating it as this script's own failure.
    set +e
    result="$(python3 "$REPO/scripts/durability_measure.py" \
        --dir "$DATA_DIR" --boot-id "$pending_boot_id" --cut-mono-ns "$pending_cut_mono_ns")"
    measure_rc=$?
    set -e
    echo "cs370-durability: cycle $cycle result: $result (durability_measure.py exit $measure_rc)"
    case "$measure_rc" in
        0)
            valid_cycles=$((valid_cycles + 1))
            ;;
        2)
            echo "cs370-durability: cycle $cycle UNMEASURABLE -- no record found for boot_id=$pending_boot_id; this is a failed cycle, not a clean one, and does not count toward valid_cycles" >&2
            ;;
        *)
            # Not one of durability_measure.py's two documented exit
            # codes: a real crash. Previously this would have silently
            # aborted the whole boot via `set -e` (pending_cut_ts left
            # set, so the next boot retries this identical measurement --
            # safe, bounded by MAX_BOOT_ATTEMPTS, but burns through that
            # budget retrying one deterministic failure instead of
            # distinct cycles, and the crash itself would only ever have
            # appeared in this boot's volatile journal, gone by the next
            # unclean reboot). Logging it here first, then re-raising the
            # same way, keeps that same bounded-safe behavior but makes it
            # visible instead of silent.
            echo "cs370-durability: cycle $cycle durability_measure.py failed unexpectedly (exit $measure_rc), not 0 or 2 -- not counted, not recorded; this boot's pending state is unchanged, so the next boot retries the identical measurement" >&2
            exit "$measure_rc"
            ;;
    esac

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
    save_state

    if [ "$valid_cycles" -ge "$CYCLES" ]; then
        echo "cs370-durability: $valid_cycles/$CYCLES valid cycles done ($cycle attempts total), stopping"
        stop_for_good
        exit 0
    fi
fi

# $RANDOM is bash's 15-bit PRNG (0-32767), not cryptographically random --
# fine here, this only needs to avoid landing on the same phase of the
# sensors' write cycle every time (see RUN_SECONDS_MIN/MAX above), not to
# resist an adversary.
RUN_SECONDS=$(( RUN_SECONDS_MIN + RANDOM % (RUN_SECONDS_MAX - RUN_SECONDS_MIN + 1) ))
echo "cs370-durability: cycle $cycle, letting the pipeline write for ${RUN_SECONDS}s before the next cut"
sleep "$RUN_SECONDS"

# $DATA_DIR/boot_id is not created fresh each boot -- seglog_next_boot_id()
# (src/store/seglog.c) reads the existing counter and rewrites it +1 at
# store startup, so the file persists the *previous* boot's id across a
# boot where the store is slow to start or never starts at all. The old
# "-z" check alone only ever catches a boot with no boot_id file at all
# (a brand new $DATA_DIR); on a normal boot it already holds last boot's
# number, so a dead/slow store here would read as a valid-looking boot_id
# that is actually stale -- recording it as pending_boot_id would have
# the *next* boot measure last boot's already-counted segments instead of
# this boot's, and could print a plausible (wrong) loss window instead of
# -1. Comparing against the highest boot_id this script has ever actually
# cut with (last_boot_id, strictly monotonic -- see seglog_next_boot_id)
# catches that: a real new boot always reads a strictly greater number.
#
# Bounded retry, not a single check: if the store is merely slow rather
# than dead, waiting a bit longer here still lets this boot measure
# cleanly. If it's still not fresh after BOOT_ID_WAIT_RETRIES, give up on
# *measuring* this boot but still reboot (via cut_now below) so the run
# keeps moving rather than stalling until a human reboots it by hand.
boot_id=""
for _attempt in $(seq 0 "$BOOT_ID_WAIT_RETRIES"); do
    boot_id="$(cat "$DATA_DIR/boot_id" 2>/dev/null || true)"
    if [ -n "$boot_id" ] && [ "$boot_id" -gt "$last_boot_id" ]; then
        break
    fi
    boot_id=""
    if [ "$_attempt" -lt "$BOOT_ID_WAIT_RETRIES" ]; then
        sleep "$BOOT_ID_WAIT_DELAY_S"
    fi
done

if [ -z "$boot_id" ]; then
    echo "cs370-durability: no fresh $DATA_DIR/boot_id after $BOOT_ID_WAIT_RETRIES retries (store hasn't started, or stayed stale vs. last_boot_id=$last_boot_id) -- this boot is not counted, rebooting anyway so the run doesn't stall" >&2
    cut_now "giving up on a fresh boot_id, not counted"
fi

cut_ts="$(now_s)"
cut_mono_ns="$(now_mono_ns)"
last_boot_id="$boot_id"
pending_cut_ts="$cut_ts"
pending_cut_mono_ns="$cut_mono_ns"
pending_boot_id="$boot_id"
pending_run_seconds="$RUN_SECONDS"
save_state

cut_now "boot_id=$boot_id, cut_ts=$cut_ts, cut_mono_ns=$cut_mono_ns"
