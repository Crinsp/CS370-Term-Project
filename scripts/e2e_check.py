"""Checks scripts/e2e.sh's resulting store log (#33 done-when criteria).

Imports tools.dump_log directly (its own docstring names the e2e test as a
client) instead of shelling out to its CLI, so decoding stays one place.

Usage: python3 scripts/e2e_check.py --dir CS370_DATA_DIR
Exit 0 and a summary on stdout if every check passes; exit 1 and the first
failures on stderr otherwise.
"""
import argparse
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))

from tools.dump_log import list_segments, read_segment  # noqa: E402

SOURCE_NAMES = {0: "dht", 1: "light"}
# Target rates (docs/DESIGN.md section 1): 0.5 Hz dht, 2 Hz light. Wide bands
# because the test deliberately drops samples during the hub-restart outage.
RATE_BANDS_HZ = {0: (0.3, 0.65), 1: (1.4, 2.2)}


def parse_args(argv=None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="python3 scripts/e2e_check.py")
    parser.add_argument("--dir", required=True, help="CS370_DATA_DIR from the e2e run")
    return parser.parse_args(argv)


def main(argv=None) -> int:
    args = parse_args(argv)
    errors = []

    seg_names = list_segments(args.dir)
    if not seg_names:
        print(f"e2e check: no segments found in {args.dir}", file=sys.stderr)
        return 1

    boot_ids = set()
    by_source = {src: [] for src in SOURCE_NAMES}  # list of (mono_ns, seq)
    corrupt = 0
    invalid = 0
    trailing = 0
    unlabeled_fake = 0

    for name in seg_names:
        seg = read_segment(Path(args.dir) / name)
        if seg.header is None or not seg.header.ok:
            errors.append(f"{name}: bad or missing segment header")
        else:
            boot_ids.add(seg.header.boot_id)
        trailing += seg.trailing_bytes
        for r in seg.records:
            if not r.crc_ok:
                corrupt += 1
                continue
            if not r.is_valid:
                invalid += 1
                continue
            if not r.is_fake:
                unlabeled_fake += 1
            if r.source in by_source:
                by_source[r.source].append((r.mono_ns, r.seq))

    if corrupt:
        errors.append(f"{corrupt} record(s) failed their CRC (corrupt)")
    if invalid:
        errors.append(f"{invalid} record(s) decoded but failed cs370_record_valid()")
    if trailing:
        errors.append(f"{trailing} trailing byte(s) left over (torn record)")
    if unlabeled_fake:
        errors.append(f"{unlabeled_fake} record(s) missing the FAKE flag (CLAUDE.md)")
    if len(boot_ids) < 2:
        errors.append(
            f"only {len(boot_ids)} store boot_id(s) seen ({sorted(boot_ids)}); "
            "expected 2+, so the kill-9 restart's recovery scan isn't showing"
        )

    total_gaps = 0
    for source, name in SOURCE_NAMES.items():
        samples = sorted(by_source[source])
        if not samples:
            errors.append(f"no {name} records at all")
            continue

        seqs = [seq for _, seq in samples]
        if seqs != sorted(set(seqs)) or len(seqs) != len(set(seqs)):
            errors.append(f"{name}: seq is not strictly increasing: {seqs}")

        gaps = sum(1 for a, b in zip(seqs, seqs[1:]) if b - a > 1)
        total_gaps += gaps

        span_ns = samples[-1][0] - samples[0][0]
        span_s = span_ns / 1e9
        rate = (len(samples) - 1) / span_s if span_s > 0 else 0.0
        lo, hi = RATE_BANDS_HZ[source]
        if not (lo <= rate <= hi):
            errors.append(
                f"{name}: rate {rate:.3f} Hz over {span_s:.1f}s ({len(samples)} samples) "
                f"outside [{lo}, {hi}] Hz"
            )

        print(f"e2e check: {name}: {len(samples)} records, {rate:.3f} Hz, {gaps} seq gap(s)")

    if total_gaps == 0:
        errors.append(
            "no seq gap seen on either source; expected one from the hub-restart drop"
        )

    print(f"e2e check: {len(seg_names)} segment(s), {len(boot_ids)} boot_id(s): {sorted(boot_ids)}")

    if errors:
        print("e2e check: FAILED", file=sys.stderr)
        for e in errors:
            print(f"  - {e}", file=sys.stderr)
        return 1

    print("e2e check: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
