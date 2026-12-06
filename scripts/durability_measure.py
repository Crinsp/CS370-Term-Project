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
by comparing wall_s span to mono_ns span within single boots' segments
-- see PROMPTLOG.md). A step landing between the last record and the
cut would silently inflate a wall-clock-based loss window by the size
of the step; mono_ns is shared between the store process and this
script's own boot (same kernel, same clock), so it isn't affected.

Usage: python3 scripts/durability_measure.py --dir DATA_DIR --boot-id N --cut-mono-ns NANOSECONDS
Prints exactly one line to stdout: <loss_window_s>,<corrupt_count>
(loss_window_s is -1 if no record at all was found for that boot_id --
unmeasurable, not zero).
"""
import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools.dump_log import list_segments, read_segment  # noqa: E402


def parse_args(argv=None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="python3 scripts/durability_measure.py")
    parser.add_argument("--dir", required=True, help="CS370_DATA_DIR")
    parser.add_argument("--boot-id", required=True, type=int, help="boot_id active at cut time")
    parser.add_argument(
        "--cut-mono-ns", required=True, type=int,
        help="CLOCK_MONOTONIC nanoseconds, recorded just before the cut, same boot/clock as the records",
    )
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    last_mono_ns = None
    corrupt = 0

    for name in list_segments(args.dir):
        seg = read_segment(Path(args.dir) / name)
        if seg.header is None or seg.header.boot_id != args.boot_id:
            continue
        if not seg.header.ok:
            corrupt += 1
        if seg.trailing_bytes:
            corrupt += 1
        for r in seg.records:
            if not r.crc_ok or not r.is_valid:
                corrupt += 1
                continue
            if last_mono_ns is None or r.mono_ns > last_mono_ns:
                last_mono_ns = r.mono_ns

    if last_mono_ns is None:
        print(f"durability_measure: no records found for boot_id={args.boot_id}", file=sys.stderr)
        loss_window = -1
    else:
        loss_window = max(0.0, (args.cut_mono_ns - last_mono_ns) / 1e9)

    print(f"{loss_window:.3f},{corrupt}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
