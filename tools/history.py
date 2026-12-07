"""Read the rollup history back (docs/design/08-history.md): decode the
32-byte per-minute rows in <data_dir>/rollup/roll-YYYYMMDD.cs370r
(src/rollup/rollup.h), verify every CRC, drop duplicates, and downsample to
whatever step a chart wants.

The functions here (read_rows, history) are meant to be imported by the
dashboard (dashboard/api.py), not just driven from the CLI below.

    python -m tools.history --metric rh [--days 30 | --from TS --to TS] [--step 3600]

--dir defaults to $CS370_DATA_DIR (or ~/.local/share/cs370/data), the same
as the store and tools.dump_log; the rollup files are in its rollup/
subdirectory. Times are wall-clock unix seconds, which are advisory: the
Pi's clock can jump (docs/DESIGN.md section 3).

Honesty rules, matching CLAUDE.md:
  * A minute or bucket with no good samples has min/max/mean of None, never
    0 -- a dead sensor must not look like a reading.
  * Time with no rows at all is reported as a gap, never interpolated.
  * Any row from FAKE data marks its bucket (and the whole result) fake.
  * A bad-CRC, malformed or torn row is counted in `problems`, never silently
    skipped.
"""
import argparse
import math
import os
import re
import struct
import sys
import zlib
from dataclasses import dataclass
from datetime import datetime, timezone

from tools.dump_log import default_data_dir

ROW_SIZE = 32
ROLLUP_SUBDIR = "rollup"
RETENTION_DAYS = 365  # src/rollup/rollup.h ROLLUP_DAYS_DEFAULT

# Little-endian, no padding: matches struct rollup_row in src/rollup/rollup.h.
_ROW_FMT = "<IBBHHHHHfffI"  # minute_s metric reserved0 n_total n_used n_suspect n_missing n_fake min max mean crc32
assert struct.calcsize(_ROW_FMT) == ROW_SIZE

METRIC_RH, METRIC_TEMP, METRIC_LUX = 0, 1, 2
METRIC_NAMES = {METRIC_RH: "rh", METRIC_TEMP: "temp", METRIC_LUX: "lux"}
NAME_TO_METRIC = {name: m for m, name in METRIC_NAMES.items()}
METRIC_UNITS = {"rh": "%RH", "temp": "degC", "lux": "lux"}

_DAY_RE = re.compile(r"^roll-(\d{4})(\d{2})(\d{2})\.cs370r$")
SECONDS_PER_DAY = 86400


@dataclass
class Row:
    minute_s: int
    metric: int
    n_total: int
    n_used: int
    n_suspect: int
    n_missing: int
    n_fake: int
    min: float
    max: float
    mean: float

    @property
    def metric_name(self) -> str:
        return METRIC_NAMES[self.metric]


def decode_row(data: bytes) -> Row | None:
    """One 32-byte row, or None if it fails any check rollup_row_valid()
    makes in C (CRC, known metric, reserved zero, minute aligned to 60,
    counts add up, finite stats)."""
    if len(data) != ROW_SIZE:
        raise ValueError(f"row must be exactly {ROW_SIZE} bytes, got {len(data)}")
    (minute_s, metric, reserved0, n_total, n_used, n_suspect, n_missing, n_fake,
     vmin, vmax, vmean, crc) = struct.unpack(_ROW_FMT, data)
    if zlib.crc32(data[: ROW_SIZE - 4]) != crc:
        return None
    if metric not in METRIC_NAMES or reserved0 != 0 or minute_s % 60 != 0:
        return None
    if n_used + n_suspect + n_missing > n_total or n_fake > n_total:
        return None
    if not (math.isfinite(vmin) and math.isfinite(vmax) and math.isfinite(vmean)):
        return None
    return Row(minute_s, metric, n_total, n_used, n_suspect, n_missing, n_fake, vmin, vmax, vmean)


def default_rollup_dir() -> str:
    return os.path.join(default_data_dir(), ROLLUP_SUBDIR)


def _day_start(name: str) -> int | None:
    """Unix seconds at 00:00 UTC of the day in a roll-YYYYMMDD.cs370r name,
    or None if name is not one (or is an impossible date)."""
    m = _DAY_RE.match(name)
    if not m:
        return None
    try:
        dt = datetime(int(m.group(1)), int(m.group(2)), int(m.group(3)), tzinfo=timezone.utc)
    except ValueError:
        return None
    return int(dt.timestamp())


def list_day_files(rollup_dir) -> list[str]:
    """Every roll-YYYYMMDD.cs370r in rollup_dir, oldest first. Raises
    FileNotFoundError if the directory does not exist."""
    found = []
    for name in os.listdir(rollup_dir):
        day = _day_start(name)
        if day is not None:
            found.append((day, name))
    found.sort()
    return [name for _, name in found]


def read_rows(rollup_dir, start: int, end: int, metric: int | None = None):
    """Rows with start <= minute_s < end (all metrics, or just `metric`),
    sorted by (minute_s, metric), duplicates removed. Returns (rows, problems):
    problems is a list of strings, one per bad row, torn tail, or unreadable
    file.

    A crash between the rollup daemon's write and its cursor save repeats
    a minute on restart (docs/design/08-history.md); the later copy in file
    order wins.
    Files whose whole day lies outside [start, end) are not opened.
    """
    problems = []
    latest: dict[tuple[int, int], Row] = {}
    for name in list_day_files(rollup_dir):
        day = _day_start(name)
        if day + SECONDS_PER_DAY <= start or day >= end:
            continue
        try:
            with open(os.path.join(rollup_dir, name), "rb") as f:
                data = f.read()
        except OSError as e:
            problems.append(f"{name}: {e}")
            continue
        whole = len(data) // ROW_SIZE
        for i in range(whole):
            row = decode_row(data[i * ROW_SIZE : (i + 1) * ROW_SIZE])
            if row is None:
                problems.append(f"{name}: bad row at offset {i * ROW_SIZE}")
                continue
            if metric is not None and row.metric != metric:
                continue
            if start <= row.minute_s < end:
                latest[(row.minute_s, row.metric)] = row
        if len(data) % ROW_SIZE:
            problems.append(f"{name}: {len(data) % ROW_SIZE} trailing bytes (torn write?)")
    rows = [latest[k] for k in sorted(latest)]
    return rows, problems


def history(rollup_dir, metric: str, start: int, end: int, step_s: int = 3600) -> dict:
    """Downsampled history of one metric ("rh", "temp" or "lux") over
    [start, end), in buckets of step_s seconds aligned to multiples of step_s.

    Returns a JSON-ready dict:
      metric, unit, from, to, step_s,
      points: [{t, min, max, mean, minutes, n_total, n_used, n_suspect,
                n_missing, n_fake, fake}]   one per bucket that has rows;
              min/max/mean are None when the bucket had no good samples
      gaps:   [{from, to}]   runs of whole buckets with no rows at all
      fake:   True if any point is fake
      problems: [str]   bad or torn rows seen while reading
    """
    if metric not in NAME_TO_METRIC:
        raise ValueError(f"unknown metric {metric!r}; expected one of {sorted(NAME_TO_METRIC)}")
    if step_s < 60 or step_s % 60 != 0:
        raise ValueError("step_s must be a positive multiple of 60")
    if end <= start:
        raise ValueError("end must be after start")

    rows, problems = read_rows(rollup_dir, start, end, NAME_TO_METRIC[metric])
    buckets: dict[int, dict] = {}
    for r in rows:
        t = r.minute_s - r.minute_s % step_s
        b = buckets.setdefault(
            t,
            {"min": None, "max": None, "sum": 0.0, "minutes": 0, "n_total": 0, "n_used": 0,
             "n_suspect": 0, "n_missing": 0, "n_fake": 0},
        )
        b["minutes"] += 1
        b["n_total"] += r.n_total
        b["n_used"] += r.n_used
        b["n_suspect"] += r.n_suspect
        b["n_missing"] += r.n_missing
        b["n_fake"] += r.n_fake
        if r.n_used > 0:
            b["min"] = r.min if b["min"] is None else min(b["min"], r.min)
            b["max"] = r.max if b["max"] is None else max(b["max"], r.max)
            b["sum"] += r.mean * r.n_used

    points = []
    for t in sorted(buckets):
        b = buckets[t]
        used = b["n_used"]
        points.append({
            "t": t,
            "min": b["min"],
            "max": b["max"],
            "mean": b["sum"] / used if used else None,
            "minutes": b["minutes"],
            "n_total": b["n_total"],
            "n_used": used,
            "n_suspect": b["n_suspect"],
            "n_missing": b["n_missing"],
            "n_fake": b["n_fake"],
            "fake": b["n_fake"] > 0,
        })

    gaps = []
    first = start - start % step_s
    run_start = None
    t = first
    while t < end:
        if t in buckets:
            if run_start is not None:
                gaps.append({"from": max(run_start, start), "to": t})
                run_start = None
        elif run_start is None:
            run_start = t
        t += step_s
    if run_start is not None:
        gaps.append({"from": max(run_start, start), "to": end})

    return {
        "metric": metric,
        "unit": METRIC_UNITS[metric],
        "from": start,
        "to": end,
        "step_s": step_s,
        "points": points,
        "gaps": gaps,
        "fake": any(p["fake"] for p in points),
        "problems": problems,
    }


def _format_time(wall_s: int) -> str:
    return datetime.fromtimestamp(wall_s, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _parse_time(value: str) -> int:
    try:
        return int(value)
    except ValueError:
        pass
    try:
        dt = datetime.fromisoformat(value)
        if dt.tzinfo is None:
            dt = dt.replace(tzinfo=timezone.utc)
        return int(dt.timestamp())
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"not a unix timestamp or ISO-8601 datetime: {value!r}"
        ) from None


def parse_args(argv=None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="python -m tools.history")
    parser.add_argument("--dir", default=None, help="data dir (default: $CS370_DATA_DIR)")
    parser.add_argument("--metric", required=True, choices=sorted(NAME_TO_METRIC))
    parser.add_argument("--days", type=int, default=None, help="last N days up to now")
    parser.add_argument("--from", dest="start", type=_parse_time, default=None)
    parser.add_argument("--to", dest="end", type=_parse_time, default=None)
    parser.add_argument("--step", type=int, default=3600, help="bucket seconds, multiple of 60")
    return parser.parse_args(argv)


def main(argv=None) -> int:
    """Returns 1 if the directory is missing, the arguments are inconsistent,
    or any bad/torn row was seen; 0 otherwise."""
    args = parse_args(argv)
    data_dir = args.dir or default_data_dir()
    rollup_dir = os.path.join(data_dir, ROLLUP_SUBDIR)
    if not os.path.isdir(rollup_dir):
        print(f"history: no such directory: {rollup_dir}", file=sys.stderr)
        return 1

    end = args.end if args.end is not None else int(datetime.now(timezone.utc).timestamp())
    if args.days is not None:
        start = end - args.days * SECONDS_PER_DAY
    elif args.start is not None:
        start = args.start
    else:
        start = end - 30 * SECONDS_PER_DAY
    try:
        result = history(rollup_dir, args.metric, start, end, args.step)
    except ValueError as e:
        print(f"history: {e}", file=sys.stderr)
        return 1

    print(f"# {result['metric']} ({result['unit']}) {_format_time(start)} .. {_format_time(end)}"
          f" step={args.step}s" + ("  FAKE DATA PRESENT" if result["fake"] else ""))
    for p in result["points"]:
        if p["n_used"] == 0:
            vals = "no good samples"
        else:
            vals = f"min={p['min']:.1f}  max={p['max']:.1f}  mean={p['mean']:.1f}"
        tags = []
        if p["fake"]:
            tags.append("FAKE")
        if p["n_suspect"]:
            tags.append(f"SUSPECT x{p['n_suspect']}")
        if p["n_missing"]:
            tags.append(f"MISSING x{p['n_missing']}")
        print(f"{_format_time(p['t'])}  {vals}  n={p['n_used']}/{p['n_total']}"
              + ("  " + " ".join(tags) if tags else ""))
    for g in result["gaps"]:
        print(f"{_format_time(g['from'])} .. {_format_time(g['to'])}  NO DATA")
    for msg in result["problems"]:
        print(f"history: {msg}", file=sys.stderr)
    return 1 if result["problems"] else 0


if __name__ == "__main__":
    sys.exit(main())
