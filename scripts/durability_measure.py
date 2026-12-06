"""Measures one durability-test cycle (#34, docs/DESIGN.md section 6):
the gap between the wall-clock moment a forced reboot was triggered and
the last durable record written before it (the "loss window"), and the
count of corrupt/invalid records found in that boot's segment(s) after
the store's own crash-recovery scan has run. Imports tools.dump_log
directly, same pattern as scripts/e2e_check.py (#33).

Usage: python3 scripts/durability_measure.py --dir DATA_DIR --boot-id N --cut-ts EPOCH_SECONDS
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
    parser.add_argument("--cut-ts", required=True, type=int, help="unix seconds, recorded before the cut")
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    last_wall_s = None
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
            if last_wall_s is None or r.wall_s > last_wall_s:
                last_wall_s = r.wall_s

    if last_wall_s is None:
        print(f"durability_measure: no records found for boot_id={args.boot_id}", file=sys.stderr)
        loss_window = -1
    else:
        loss_window = max(0, args.cut_ts - last_wall_s)

    print(f"{loss_window},{corrupt}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
