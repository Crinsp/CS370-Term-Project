"""Measures one durability-test cycle (#34, docs/DESIGN.md section 6):
the gap between the moment a forced reboot was triggered and the last
durable record written before it (the "loss window"), and the count of
corrupt/invalid records found in that boot's segment(s) after the
store's own crash-recovery scan has run. Imports tools.dump_log
directly, same pattern as scripts/e2e_check.py (#33).

The loss window is computed on CLOCK_MONOTONIC (--cut-mono-ns vs each
record's own mono_ns, src/common/record.h), not on wall_s: this Pi has
no RTC (confirmed via `timedatectl`), and systemd-timesyncd steps the
wall clock by tens of seconds during a fair number of boots (confirmed
by comparing wall_s span to mono_ns span within single boots' segments).
A step landing between the last record and the cut would silently
inflate a wall-clock-based loss window by the size of the step; mono_ns
is shared between the store process and this script's own boot (same
kernel, same clock), so it isn't affected.

--cut-mono-ns is read in durability_cycle.sh before that value's own
atomic_write (temp file + fsync + rename + directory fsync) to the state
file -- it has to be durable before the unclean cut, and persisting it
takes nonzero time, so it is captured slightly *before* the real cut
instant. The loss window this script reports is therefore a slight
underestimate of the true gap (bounded by how long that atomic_write
takes, typically low milliseconds), never an overestimate; the max(0.0,
...) clamp below exists for exactly this reason, so a record stamped in
that same narrow window can legitimately report a 0.000s loss window
(see docs/DESIGN.md section 6).

Usage: python3 scripts/durability_measure.py --dir DATA_DIR --boot-id N --cut-mono-ns NANOSECONDS
Always prints exactly one line to stdout: <loss_window_s>,<corrupt_count>
(loss_window_s is -1.000 when no record at all was found for that boot_id
-- unmeasurable, not zero). Exit code tells a caller which case it was,
rather than making them pattern-match the printed float: 0 for a normal
measurement, 2 for unmeasurable (the row is still printed either way).
Callers must not treat a nonzero exit as "ignore this row" -- it still
needs recording -- only as "don't count this cycle as done" (see
durability_cycle.sh's use of valid_cycles vs. the plain cycle counter).
"""
import argparse
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools.dump_log import list_segments, read_segment, segment_boot_id  # noqa: E402

NS_PER_S = 1_000_000_000

# How many times to re-read from disk, and how long to wait between reads,
# when the only corruption seen is a good-header segment with a nonzero
# trailing tail -- see measure()'s docstring for why that specific shape
# gets a retry instead of an immediate verdict.
RECOVERY_RETRIES = 4
RECOVERY_RETRY_DELAY_S = 0.25


def parse_args(argv=None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="python3 scripts/durability_measure.py")
    parser.add_argument("--dir", required=True, help="CS370_DATA_DIR")
    parser.add_argument("--boot-id", required=True, type=int, help="boot_id active at cut time")
    parser.add_argument(
        "--cut-mono-ns", required=True, type=int,
        help="CLOCK_MONOTONIC nanoseconds, recorded just before the cut, same boot/clock as the records",
    )
    return parser.parse_args(argv)


def _scan(data_dir, boot_id: int):
    """One pass over data_dir's segments for boot_id. Returns
    (last_mono_ns, corrupt, recovery_race): recovery_race is True iff the
    *only* corruption this pass found was a good-header segment with a
    nonzero trailing tail (not yet folded into corrupt -- see measure())."""
    last_mono_ns = None
    corrupt = 0
    recovery_race = False

    for name in list_segments(data_dir):
        if segment_boot_id(name) != boot_id:
            continue
        seg = read_segment(Path(data_dir) / name)
        if seg.header is None:
            # Too short to hold a header: a segment-header write torn by
            # the power cut this test deliberately causes. Nothing else
            # to read from it, but it is corruption, not an empty boot.
            corrupt += 1
            continue
        if not seg.header.ok:
            corrupt += 1
            if seg.trailing_bytes:
                corrupt += 1  # a bad header is never recovered (see measure()); not a race
        elif seg.trailing_bytes:
            recovery_race = True
        for r in seg.records:
            if not r.crc_ok or not r.is_valid:
                corrupt += 1
                continue
            if last_mono_ns is None or r.mono_ns > last_mono_ns:
                last_mono_ns = r.mono_ns

    return last_mono_ns, corrupt, recovery_race


def measure(
    data_dir, boot_id: int, cut_mono_ns: int,
    retries: int = RECOVERY_RETRIES, retry_delay_s: float = RECOVERY_RETRY_DELAY_S,
    sleep=time.sleep,
) -> tuple[float, int]:
    """Returns (loss_window_s, corrupt_count) for one boot's segment(s).

    Segments are attributed to boot_id by filename (seg-<boot_id>-<index>.cs370),
    not by the header's own boot_id field: a torn or corrupt header has no
    boot_id worth trusting, and a too-short segment has no header at all --
    both must still count as corrupt for *this* boot, not be silently
    skipped because there was nothing to compare against.

    A good-header segment with a nonzero trailing tail gets a few retried
    re-reads from disk before counting as corrupt: the store truncates
    exactly this kind of torn tail at startup (seglog_recover(),
    src/store/seglog.c), and durability_cycle.sh's SETTLE_SECONDS sleep
    before calling this script is a fixed guess at how long that recovery
    takes, not a guarantee it has finished. A bad (unrecognized) header is
    never touched by recovery -- seglog_recover() returns early and leaves
    it exactly as found -- so that case is never treated as a race.
    """
    last_mono_ns = corrupt = recovery_race = None
    for attempt in range(retries + 1):
        last_mono_ns, corrupt, recovery_race = _scan(data_dir, boot_id)
        if not recovery_race or attempt == retries:
            break
        sleep(retry_delay_s)

    if recovery_race:
        corrupt += 1  # retries exhausted: a real torn tail, not a race

    if last_mono_ns is None:
        return -1.0, corrupt
    return max(0.0, (cut_mono_ns - last_mono_ns) / NS_PER_S), corrupt


def main(argv=None) -> int:
    args = parse_args(argv)
    loss_window, corrupt = measure(args.dir, args.boot_id, args.cut_mono_ns)

    print(f"{loss_window:.3f},{corrupt}")
    if loss_window < 0:
        print(f"durability_measure: no records found for boot_id={args.boot_id}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
