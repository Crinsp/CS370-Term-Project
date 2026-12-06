"""Read the store's segment log back (docs/DESIGN.md section 4): decode
32-byte records (src/common/record.h) and 32-byte segment headers
(src/store/seglog.h), verify every CRC, and report bad records and bad
headers instead of hiding them.

The decoding functions here (decode_record, read_segment, list_segments)
are meant to be imported directly by other Python code (the dashboard,
the evaluation harness, the end-to-end test), not just driven from the
CLI below.

    python -m tools.dump_log [--dir PATH] [--since TS] [--source dht|light]

--dir defaults to $CS370_DATA_DIR, or ~/.local/share/cs370/data, matching
the store (src/store/main.c). --since takes a unix timestamp or an
ISO-8601 datetime and filters on the record's wall_s (advisory: the clock
can jump, same as the store's own doc comments say).

Reading while the store is live: the segment it is currently appending to
can be read mid-write. In practice this should not produce a torn
trailing record -- the store's own writes are whole 32-byte records, and
a single write() of that size is atomic against a concurrent reader on a
regular file -- but a retried short write (EINTR, ENOSPC) could in
principle still be caught mid-record. Trailing bytes are reported as
possible corruption either way, since the newest segment is also the one
most likely to show a genuine crash's torn tail, and softening that
check would hide the real case along with the rare transient one.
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
from pathlib import Path

RECORD_SIZE = 32
HEADER_SIZE = 32
MAGIC = b"CS370SEG"
SEGLOG_VERSION = 1  # src/store/seglog.h

# Little-endian, no padding: matches the C structs' field order exactly
# (src/common/record.h, src/store/seglog.h both choose field order so
# there is no compiler padding to account for).
_RECORD_FMT = "<QIIfHhBB2sI"  # mono_ns seq wall_s lux rh temp_c source flags reserved crc32
_HEADER_FMT = "<8sQQII"  # magic boot_id boot_wall_s version crc32

SOURCE_DHT = 0
SOURCE_LIGHT = 1
SOURCE_COUNT = 2

SOURCE_NAMES = {SOURCE_DHT: "dht", SOURCE_LIGHT: "light"}
NAME_TO_SOURCE = {name: source for source, name in SOURCE_NAMES.items()}

FLAG_FAKE = 1 << 0
FLAG_SUSPECT = 1 << 1
FLAG_MISSING = 1 << 2
FLAGS_MASK = FLAG_FAKE | FLAG_SUSPECT | FLAG_MISSING

_SEG_RE = re.compile(r"^seg-(\d+)-(\d+)\.cs370$")


def segment_boot_id(name: str) -> int | None:
    """The boot_id encoded in a segment's filename (seg-<boot_id>-<index>.cs370),
    or None if name isn't a segment filename at all. Public and separate from
    _SEG_RE itself so callers outside this module (scripts/durability_measure.py)
    have a stable name to import instead of reaching into a private regex."""
    m = _SEG_RE.match(name)
    return int(m.group(1)) if m else None


@dataclass
class SegmentHeader:
    boot_id: int
    boot_wall_s: int
    version: int
    magic_ok: bool
    crc_ok: bool

    @property
    def version_ok(self) -> bool:
        """False for any version but the one this module knows how to
        decode records for: a different version's records could have a
        different layout, which this would otherwise decode under the
        current one and get plausible-looking but wrong values."""
        return self.version == SEGLOG_VERSION

    @property
    def ok(self) -> bool:
        return self.magic_ok and self.crc_ok and self.version_ok


@dataclass
class Record:
    """A decoded 32-byte record. crc_ok False means every other field here
    is meaningless -- the bytes are corrupt, not just unlucky -- so
    callers must check crc_ok before trusting seq, source or any value."""

    offset: int
    crc_ok: bool
    is_valid: bool = True  # meaningful only when crc_ok; see decode_record
    seq: int = 0
    source: int = 0
    wall_s: int = 0
    mono_ns: int = 0
    temp_c: float | None = None  # degC, DHT only, None if not applicable or MISSING
    rh: float | None = None  # %RH, DHT only
    lux: float | None = None  # LIGHT only
    is_fake: bool = False
    is_suspect: bool = False
    is_missing: bool = False

    @property
    def source_name(self) -> str:
        return SOURCE_NAMES.get(self.source, f"unknown({self.source})")

    def labels(self) -> str:
        """FAKE/SUSPECT/MISSING/INVALID, space-separated, fixed order,
        empty if none apply. CLAUDE.md: fake data is labeled everywhere it
        appears, so this is never left off a line where it's set."""
        tags = []
        if self.is_fake:
            tags.append("FAKE")
        if self.is_suspect:
            tags.append("SUSPECT")
        if self.is_missing:
            tags.append("MISSING")
        if not self.is_valid:
            tags.append("INVALID")
        return " ".join(tags)


@dataclass
class Segment:
    name: str
    header: SegmentHeader | None  # None if the file is too short to hold one
    records: list[Record]
    trailing_bytes: int  # bytes left after the last whole record; 0 normally


def decode_header(data: bytes) -> SegmentHeader:
    if len(data) != HEADER_SIZE:
        raise ValueError(f"header must be exactly {HEADER_SIZE} bytes, got {len(data)}")
    magic, boot_id, boot_wall_s, version, crc = struct.unpack(_HEADER_FMT, data)
    return SegmentHeader(
        boot_id=boot_id,
        boot_wall_s=boot_wall_s,
        version=version,
        magic_ok=magic == MAGIC,
        crc_ok=zlib.crc32(data[: HEADER_SIZE - 4]) == crc,
    )


def decode_record(data: bytes, offset: int = 0) -> Record:
    """Decodes one 32-byte record. Always returns a Record, even for a bad
    CRC (see the Record docstring): the caller decides how to report it."""
    if len(data) != RECORD_SIZE:
        raise ValueError(f"record must be exactly {RECORD_SIZE} bytes, got {len(data)}")
    mono_ns, seq, wall_s, lux, rh, temp_c, source, flags, reserved, crc = struct.unpack(
        _RECORD_FMT, data
    )
    if zlib.crc32(data[: RECORD_SIZE - 4]) != crc:
        return Record(offset=offset, crc_ok=False)

    is_missing = bool(flags & FLAG_MISSING)
    has_th = source == SOURCE_DHT and not is_missing
    has_lux = source == SOURCE_LIGHT and not is_missing

    # Mirrors cs370_record_valid() (src/common/record.h) beyond the CRC
    # already checked above. The CRC only catches corruption after a
    # record was written; it says nothing about whether the writer itself
    # had a bug, since a buggy write is still self-consistent with its own
    # CRC. Every record written by the real store already passed the C
    # check before being stored, so a CRC-valid-but-invalid record here
    # means a different or buggy writer, not ordinary disk corruption.
    is_valid = (
        source < SOURCE_COUNT
        and not (flags & ~FLAGS_MASK)
        and reserved == b"\x00\x00"
        and math.isfinite(lux)
        and lux >= 0.0
        and (has_th or (temp_c == 0 and rh == 0))
        and (has_lux or lux == 0.0)
    )

    return Record(
        offset=offset,
        crc_ok=True,
        is_valid=is_valid,
        seq=seq,
        source=source,
        wall_s=wall_s,
        mono_ns=mono_ns,
        temp_c=temp_c / 10.0 if has_th else None,
        rh=rh / 10.0 if has_th else None,
        lux=lux if has_lux else None,
        is_fake=bool(flags & FLAG_FAKE),
        is_suspect=bool(flags & FLAG_SUSPECT),
        is_missing=is_missing,
    )


def read_segment(path) -> Segment:
    """Decodes one segment file in full. A header too short or failing its
    own magic/CRC check is reported via SegmentHeader.ok, not raised: the
    file is still worth reporting on, not an exception to catch."""
    data = Path(path).read_bytes()
    name = os.path.basename(path)
    if len(data) < HEADER_SIZE:
        return Segment(name=name, header=None, records=[], trailing_bytes=len(data))

    header = decode_header(data[:HEADER_SIZE])
    body = data[HEADER_SIZE:]
    n_whole = len(body) // RECORD_SIZE
    records = [
        decode_record(
            body[i * RECORD_SIZE : (i + 1) * RECORD_SIZE], offset=HEADER_SIZE + i * RECORD_SIZE
        )
        for i in range(n_whole)
    ]
    trailing = len(body) - n_whole * RECORD_SIZE
    return Segment(name=name, header=header, records=records, trailing_bytes=trailing)


def list_segments(data_dir) -> list[str]:
    """Every seg-<boot_id>-<index>.cs370 in data_dir, oldest first: sorted
    numerically by (boot_id, index), not lexicographically (seg-1-10 must
    sort after seg-1-2, not before it)."""
    found = []
    for name in os.listdir(data_dir):
        m = _SEG_RE.match(name)
        if m:
            found.append((int(m.group(1)), int(m.group(2)), name))
    found.sort()
    return [name for _, _, name in found]


def default_data_dir() -> str:
    """$CS370_DATA_DIR, or ~/.local/share/cs370/data; matches
    src/store/main.c's data_dir() exactly, so this tool points at the real
    store's output with no flags needed."""
    env = os.environ.get("CS370_DATA_DIR")
    if env:
        return env
    return os.path.join(os.path.expanduser("~"), ".local", "share", "cs370", "data")


def _format_wall(wall_s: int) -> str:
    return datetime.fromtimestamp(wall_s, tz=timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def _format_record(seg_name: str, r: Record) -> str:
    if not r.crc_ok:
        return f"{seg_name}  offset={r.offset}  BAD CRC"

    parts = [seg_name, f"wall={_format_wall(r.wall_s)}", f"seq={r.seq}", r.source_name]
    if r.is_missing:
        parts.append("MISSING")
    elif r.source == SOURCE_DHT:
        parts.append(f"temp={r.temp_c:.1f}C")
        parts.append(f"rh={r.rh:.1f}%")
    elif r.source == SOURCE_LIGHT:
        parts.append(f"lux={r.lux:.1f}")

    # MISSING is already in parts above; everything else labels() would
    # add (FAKE, SUSPECT, INVALID) goes on the end if any apply.
    extra = [tag for tag, present in (
        ("FAKE", r.is_fake),
        ("SUSPECT", r.is_suspect),
        ("INVALID", not r.is_valid),
    ) if present]
    if extra:
        parts.append(" ".join(extra))
    return "  ".join(parts)


def _parse_since(value: str) -> int:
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
    parser = argparse.ArgumentParser(prog="python -m tools.dump_log")
    parser.add_argument("--dir", default=None, help="data dir (default: $CS370_DATA_DIR)")
    parser.add_argument("--since", type=_parse_since, default=None, help="unix ts or ISO-8601")
    parser.add_argument("--source", choices=sorted(NAME_TO_SOURCE), default=None)
    return parser.parse_args(argv)


def main(argv=None) -> int:
    """Returns 1 if the directory is missing or unreadable, or if any
    corruption was seen (a bad/too-short header, a bad-CRC or
    structurally invalid record, a torn trailing record, or a segment
    that vanished mid-scan) -- a caller scripting against this (the
    evaluation, the end-to-end test) can tell a clean run from a
    corrupted one without parsing stderr text. 0 otherwise."""
    args = parse_args(argv)
    data_dir = args.dir or default_data_dir()
    if not os.path.isdir(data_dir):
        print(f"dump_log: no such directory: {data_dir}", file=sys.stderr)
        return 1

    try:
        names = list_segments(data_dir)
    except OSError as e:
        print(f"dump_log: {e}", file=sys.stderr)
        return 1

    want_source = NAME_TO_SOURCE[args.source] if args.source else None
    problems = False
    for seg_name in names:
        try:
            seg = read_segment(os.path.join(data_dir, seg_name))
        except OSError as e:
            # Deleted by the store's own rotation/retention between the
            # listing above and this read, or otherwise unreadable:
            # logged and counted, not a crash.
            print(f"{seg_name}: {e}", file=sys.stderr)
            problems = True
            continue

        if seg.header is None:
            print(
                f"{seg_name}: {seg.trailing_bytes} bytes, too short for a header, "
                f"skipping file",
                file=sys.stderr,
            )
            problems = True
            continue
        if not seg.header.ok:
            print(
                f"{seg_name}: bad header (magic/CRC/version), skipping file", file=sys.stderr
            )
            problems = True
            continue
        for r in seg.records:
            if not r.crc_ok or not r.is_valid:
                problems = True
            elif want_source is not None and r.source != want_source:
                continue
            elif args.since is not None and r.wall_s < args.since:
                continue
            # A bad-CRC or structurally invalid record is reported
            # unconditionally: its fields can't be fully trusted, so
            # filtering on them would hide it.
            print(_format_record(seg_name, r))
        if seg.trailing_bytes:
            print(
                f"{seg_name}: {seg.trailing_bytes} trailing bytes after the last "
                f"whole record (torn write?)",
                file=sys.stderr,
            )
            problems = True
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
