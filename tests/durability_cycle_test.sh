#!/usr/bin/env bash
# Integration test for scripts/durability_cycle.sh's state machine (#34
# review: "no automated tests for the cycle logic"). Runs the real script
# against a throwaway STATE_DIR/DATA_DIR, with the real sysrq trigger and
# systemctl replaced by harmless stand-ins via the CS370_DURABILITY_* env
# overrides and a PATH shim -- nothing here ever reboots anything or
# touches a real systemd unit. Not wired into `python -m unittest
# discover`: this is bash testing bash, a different runner.
#
# Covers: the DONE sentinel, the boot-attempt cap (independent of
# valid_cycles), and the valid_cycles/unmeasurable distinction -- an
# unmeasurable cycle (durability_measure.py returns -1) must not count
# toward "done", even though it still gets a results.csv row.
#
# Run: bash tests/durability_cycle_test.sh
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CYCLE_SH="$REPO/scripts/durability_cycle.sh"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

FAKE_BIN="$WORK/bin"
mkdir -p "$FAKE_BIN"
cat > "$FAKE_BIN/systemctl" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
chmod +x "$FAKE_BIN/systemctl"

STATE_DIR="$WORK/state"
DATA_DIR="$WORK/data"
SYSRQ="$WORK/sysrq"
SYSRQ_CONTROL="$WORK/sysrq-control"
mkdir -p "$DATA_DIR"
# A real `echo b > /proc/sysrq-trigger` reboots immediately -- the script
# never executes another line, successful or not. A plain file doesn't
# model that: the write just succeeds and the script carries on to
# cut_now's "should not return" fallback, which is wrong for a *working*
# cut (and, since the #34 review's fix, now also clears pending state --
# exactly the state the *next* simulated boot needs to still be there).
# A FIFO with no reader does model it: the write's open() blocks
# forever, so the script truly never reaches another line, same as a
# real reboot -- run_boot below kills it with `timeout` and treats that
# (rc 124) as "the cut happened", not a failure.
mkfifo "$SYSRQ"
printf '1' > "$SYSRQ_CONTROL"  # "enabled" -- the real host's own sysrq setting must not affect this test

export PATH="$FAKE_BIN:$PATH"
export CS370_DURABILITY_STATE_DIR="$STATE_DIR"
export CS370_DATA_DIR="$DATA_DIR"
export CS370_DURABILITY_SYSRQ_TRIGGER="$SYSRQ"
export CS370_DURABILITY_SYSRQ_CONTROL="$SYSRQ_CONTROL"
export CS370_DURABILITY_CUT_FAILSAFE_SLEEP_S=0
export CS370_DURABILITY_RUN_SECONDS_MIN=0
export CS370_DURABILITY_RUN_SECONDS_MAX=0
export CS370_DURABILITY_SETTLE_SECONDS=0
export CS370_DURABILITY_BOOT_ID_WAIT_RETRIES=1
export CS370_DURABILITY_BOOT_ID_WAIT_DELAY_S=0

fail() { echo "FAIL: $1" >&2; exit 1; }

# `timeout`'s own exit code for "killed the command after it hung" -- the
# expected outcome of a successful simulated cut (see the SYSRQ FIFO
# comment above), not a failure.
readonly CUT_RC=124

# $1=label $2=expected_rc $3=actual_rc $4=output $5=substring-that-must-appear
assert_boot() {
    local label="$1" expected_rc="$2" actual_rc="$3" output="$4" must_contain="$5"
    [ "$actual_rc" -eq "$expected_rc" ] || fail "$label: exit $actual_rc, expected $expected_rc. Output:
$output"
    if [ -n "$must_contain" ]; then
        case "$output" in
            *"$must_contain"*) ;;
            *) fail "$label: expected output to contain '$must_contain'. Output:
$output" ;;
        esac
    fi
    echo "ok: $label"
}

run_boot() {
    # Runs one simulated boot, capturing combined output and exit code
    # without tripping this test script's own `set -e`. A 3s timeout
    # bounds every call: a boot that actually reaches the real trigger
    # write blocks forever on the SYSRQ FIFO (see above) and is killed
    # rather than hanging the suite; every other path finishes quickly
    # (every sleep is overridden to 0 above, but durability_measure.py
    # is a real python3 subprocess, so a too-tight timeout can fire
    # before a boot that also measures reaches its own second cut).
    set +e
    BOOT_OUTPUT="$(timeout 3 "$CYCLE_SH" 2>&1)"
    BOOT_RC=$?
    set -e
}

write_boot_id() { printf '%s' "$1" > "$DATA_DIR/boot_id"; }

# $1=boot_id $2=mono_ns -- one clean, valid DHT record (CS370_DATA_DIR
# convention: seg-<boot_id>-0.cs370, src/store/seglog.h / record.h layout,
# same packing tests/test_dump_log.py's pack_header/pack_record use).
write_segment() {
    local boot_id="$1" mono_ns="$2"
    python3 -c "
import struct, sys, zlib
boot_id, mono_ns, path = int(sys.argv[1]), int(sys.argv[2]), sys.argv[3]
hbody = struct.pack('<8sQQI', b'CS370SEG', boot_id, 0, 1)
header = hbody + struct.pack('<I', zlib.crc32(hbody))
rbody = struct.pack('<QIIfHhBB2s', mono_ns, 0, 0, 0.0, 0, 0, 0, 0, b'\\0\\0')
record = rbody + struct.pack('<I', zlib.crc32(rbody))
open(path, 'wb').write(header + record)
" "$boot_id" "$mono_ns" "$DATA_DIR/seg-$boot_id-0.cs370"
}

# --- Test 1: DONE sentinel stops immediately, before anything else ---
mkdir -p "$STATE_DIR"
touch "$STATE_DIR/DONE"
run_boot
assert_boot "DONE sentinel" 0 "$BOOT_RC" "$BOOT_OUTPUT" "DONE sentinel present"
rm -rf "$STATE_DIR"

# --- Test 2: boot-attempt cap trips independently of the cycle counter ---
# Each boot with no boot_id available now reboots anyway after its bounded
# wait (#34 review: the old version just exited 0 and stalled here forever
# instead) -- the cap must still trip on attempt count, not on cuts.
export CS370_DURABILITY_MAX_BOOT_ATTEMPTS=2
export CS370_DURABILITY_CYCLES=100  # never reachable here: no boot_id ever appears
rm -f "$DATA_DIR/boot_id"
run_boot; assert_boot "boot_attempt 1/2: no boot_id, reboots anyway" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "rebooting anyway"
run_boot; assert_boot "boot_attempt 2/2: no boot_id, reboots anyway" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "rebooting anyway"
run_boot; assert_boot "boot_attempt cap trips" 1 "$BOOT_RC" "$BOOT_OUTPUT" "exceeds the 2 cap"
[ -e "$STATE_DIR/DONE" ] || fail "boot_attempt cap: stop_for_good should have left a DONE sentinel"
unset CS370_DURABILITY_MAX_BOOT_ATTEMPTS
rm -rf "$STATE_DIR"

# --- Test 3: valid_cycles vs. plain attempts, across an unmeasurable cycle ---
export CS370_DURABILITY_CYCLES=2
export CS370_DURABILITY_MAX_BOOT_ATTEMPTS=20
rm -f "$DATA_DIR"/seg-*.cs370 "$DATA_DIR/boot_id"

# Boot A: first-ever boot, no pending cut -- cuts right away as boot_id=101.
write_boot_id 101
run_boot
assert_boot "boot A: first cut" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "cutting now (boot_id=101"

# Boot B: boot_id=101's segment is in place and valid -- measures cycle 0
# as a real (not unmeasurable) cycle, then immediately cuts again as
# boot_id=102, all in this one invocation (matches the real script: no
# `exit` between the measure block and the next cut when more are needed).
write_segment 101 1
write_boot_id 102
run_boot
assert_boot "boot B: measures cycle 0, cuts again" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "cycle 0 result: "
case "$BOOT_OUTPUT" in
    *"UNMEASURABLE"*) fail "boot B: cycle 0 had a real segment, must not be UNMEASURABLE:
$BOOT_OUTPUT" ;;
esac
case "$BOOT_OUTPUT" in *"cutting now (boot_id=102"*) ;; *) fail "boot B: expected a second cut in the same boot:
$BOOT_OUTPUT" ;; esac

# Boot C: boot_id=102 got NO segment at all (simulates a boot that never
# got far enough to write anything) -- cycle 1 must be UNMEASURABLE and
# must NOT advance valid_cycles, even though it still gets logged and a
# results.csv row. Then cuts again as boot_id=103.
write_boot_id 103
run_boot
assert_boot "boot C: cycle 1 is unmeasurable" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "UNMEASURABLE"
case "$BOOT_OUTPUT" in *"cutting now (boot_id=103"*) ;; *) fail "boot C: expected a third cut:
$BOOT_OUTPUT" ;; esac
# shellcheck disable=SC1090
( . "$STATE_DIR/state"; [ "$valid_cycles" -eq 1 ] || fail "after boot C: valid_cycles should be 1 (the unmeasurable cycle must not count), got $valid_cycles"; [ "$cycle" -eq 2 ] || fail "after boot C: cycle (attempt label) should be 2, got $cycle" )

# Boot D: boot_id=103's segment is in place -- measuring it completes the
# 2nd *valid* cycle (valid_cycles reaches CYCLES=2) despite 3 attempts
# having happened, and the harness must stop for good.
write_segment 103 1
run_boot
assert_boot "boot D: final valid cycle stops the harness" 0 "$BOOT_RC" "$BOOT_OUTPUT" "2/2 valid cycles done (3 attempts total)"
[ -e "$STATE_DIR/DONE" ] || fail "boot D: expected a DONE sentinel after the valid-cycle cap"

# A results.csv row must exist for all 3 attempts, with cycle 1's loss
# window reading exactly the unmeasurable sentinel (-1.000), never 0 --
# the #34 review's point that an unmeasurable cycle must not look clean.
results="$(cat "$STATE_DIR/results.csv")"
case "$results" in
    *$'\n'1,102,*,-1.000,0$'\n'*) ;;
    *) fail "results.csv: expected cycle 1's row to read -1.000,0 (unmeasurable). Got:
$results" ;;
esac
line_count="$(printf '%s\n' "$results" | wc -l)"
[ "$line_count" -eq 4 ] || fail "results.csv: expected a header + 3 rows (4 lines), got $line_count:
$results"
echo "ok: boot D + results.csv shape"

# Boot E: DONE is now set -- confirms stop_for_good's sentinel actually
# prevents a further boot from doing anything at all.
run_boot
assert_boot "boot E: DONE from boot D stops further boots" 0 "$BOOT_RC" "$BOOT_OUTPUT" "DONE sentinel present"

# --- Test 4: a stale $DATA_DIR/boot_id must not be recorded as a new cut ---
# (#34 review: seglog_next_boot_id() rewrites boot_id at store startup, so
# the file persists the *previous* boot's number across a boot where the
# store is slow or never starts -- the old "-z" check alone only caught a
# totally fresh data dir, not this.)
rm -rf "$STATE_DIR"
rm -f "$DATA_DIR"/seg-*.cs370 "$DATA_DIR/boot_id"
unset CS370_DURABILITY_MAX_BOOT_ATTEMPTS
export CS370_DURABILITY_CYCLES=100  # not what this test is about; keep it from ever tripping
export CS370_DURABILITY_MAX_BOOT_ATTEMPTS=20

# Boot F: first-ever cut, boot_id=300 accepted (nothing to be stale
# against yet) -- establishes last_boot_id=300.
write_boot_id 300
run_boot
assert_boot "boot F: first cut, boot_id=300 accepted" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "cutting now (boot_id=300"

# Boot G: boot_id=300's segment is in place (so the *measurement* half of
# this boot succeeds), but $DATA_DIR/boot_id was never updated -- the
# store this boot is modeled as dead/slow. Must measure cycle 0 for real,
# then -- after its bounded wait for a fresh id gives up -- still reboot
# anyway rather than stall (#34 review), just without counting this boot
# as a new measured cut.
write_segment 300 1
run_boot
assert_boot "boot G: measures cycle 0, then reboots anyway despite the stale boot_id" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "stale vs. last_boot_id=300"
case "$BOOT_OUTPUT" in *"cutting now (giving up"*) ;; *) fail "boot G: must still reboot even though the stale boot_id isn't counted as a new cut:
$BOOT_OUTPUT" ;; esac
# shellcheck disable=SC1090
( . "$STATE_DIR/state"
  [ "$valid_cycles" -eq 1 ] || fail "after boot G: valid_cycles should be 1, got $valid_cycles"
  [ "$last_boot_id" -eq 300 ] || fail "after boot G: last_boot_id should stay 300 (the stale read must not update it), got $last_boot_id"
  [ -z "$pending_cut_ts" ] || fail "after boot G: no new cut should be pending on a stale boot_id" )

# Boot H: the store finally starts under a real new boot_id (301) --
# must now be accepted and cut.
write_boot_id 301
run_boot
assert_boot "boot H: fresh boot_id=301 is accepted after the stale skip" "$CUT_RC" "$BOOT_RC" "$BOOT_OUTPUT" "cutting now (boot_id=301"

# --- Test 5: sysrq disabled is a distinct, diagnosable failure ---
rm -rf "$STATE_DIR"
rm -f "$DATA_DIR"/seg-*.cs370
write_boot_id 400
printf '0' > "$SYSRQ_CONTROL"  # fully disabled
run_boot
assert_boot "boot I: sysrq disabled is caught before the trigger write" 1 "$BOOT_RC" "$BOOT_OUTPUT" "sysrq fully disabled"
case "$BOOT_OUTPUT" in *"cutting now"*) fail "boot I: must not have attempted the cut once sysrq reads 0:
$BOOT_OUTPUT" ;; esac

# --- Test 6: an aborted cut must not look pending to the next boot ---
# (#34 review: boot I's cut never happened, but it already saved
# pending_cut_ts before cut_now ran. If that survives, the next real
# boot would measure its own fresh segments against a cut_mono_ns from
# boot I's monotonic clock -- a different boot, a meaningless number --
# and credit it as a valid cycle. abort_cut() must clear it first.)
# shellcheck disable=SC1090
( . "$STATE_DIR/state"
  [ -z "$pending_cut_ts" ] || fail "after boot I: pending_cut_ts must be cleared when the cut itself failed, got '$pending_cut_ts'" )
echo "ok: boot I leaves no pending cut behind"

printf '1' > "$SYSRQ_CONTROL"  # restore for anything that runs after
run_boot
case "$BOOT_OUTPUT" in *"measuring cycle"*) fail "boot J: must not measure a cycle from boot I's aborted cut:
$BOOT_OUTPUT" ;; esac
# shellcheck disable=SC1090
( . "$STATE_DIR/state"
  [ "$valid_cycles" -eq 0 ] || fail "boot J: valid_cycles must still be 0 -- boot I's aborted cut must not have been scored, got $valid_cycles" )
echo "ok: boot J: no bogus cycle credited from the aborted cut"

# --- Test 7: the trigger write's own failure also aborts the cut cleanly ---
# (#34 review: boot I only covers the sysrq-disabled preflight. The
# trigger write itself can fail too -- EPERM, ENOENT -- via a completely
# different code path (the `|| abort_cut ...` on the write itself,
# scripts/durability_cycle.sh), which needs its own direct coverage.)
rm -rf "$STATE_DIR"
rm -f "$DATA_DIR"/seg-*.cs370
write_boot_id 500
export CS370_DURABILITY_SYSRQ_TRIGGER="$WORK/no-such-dir/trigger"  # write fails: ENOENT
run_boot
assert_boot "boot K: the trigger write itself failing is caught and logged" 1 "$BOOT_RC" "$BOOT_OUTPUT" "write to $WORK/no-such-dir/trigger failed"
case "$BOOT_OUTPUT" in *"cutting now"*) ;; *) fail "boot K: expected the cut to have been attempted before the write failed:
$BOOT_OUTPUT" ;; esac
# shellcheck disable=SC1090
( . "$STATE_DIR/state"
  [ -z "$pending_cut_ts" ] || fail "after boot K: pending_cut_ts must be cleared when the trigger write itself fails, got '$pending_cut_ts'" )
echo "ok: boot K leaves no pending cut behind either"
export CS370_DURABILITY_SYSRQ_TRIGGER="$SYSRQ"  # restore the FIFO for anything after

echo "all durability_cycle.sh tests passed"
