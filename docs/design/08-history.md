# 8. Long-term history (365-day rollup)

Status: proposed, added after the M2 snapshot. Owner: Gerritt. The raw store (page 4) is unchanged.

## Why

The store keeps raw 32-byte records for 14 days (about 100 MB). A keeper wants to see months. Keeping raw records for a year would take about 2.5 GB and a chart would have to scan all of it on a Pi. Instead a separate rollup log keeps one summary row per metric per minute for 365 days: about 50 MB, small enough to read for a whole-year chart.

## Data flow

`store segments (seg-*.cs370, read-only)` -> `rollup` daemon (C) -> `$CS370_DATA_DIR/rollup/roll-YYYYMMDD.cs370r` -> `tools/history.py` -> `dashboard/api.py` -> web GUI (not built).

The rollup tails the store's segment files on disk. It never writes to them, and nothing in the hub or store changes.

## Row format

`struct rollup_row` in `src/rollup/rollup.h`: 32 bytes, little-endian, no padding, CRC-32 of bytes 0-27 last (the same conventions as `record.h`). `tools/history.py` decodes it and mirrors `rollup_row_valid()`.

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | `minute_s` | u32 | wall-clock unix seconds, multiple of 60 (advisory: the clock can jump) |
| 4 | `metric` | u8 | 0 = rh (%RH), 1 = temp (degC), 2 = lux |
| 5 | `reserved0` | u8 | must be zero |
| 6 | `n_total` | u16 | records seen this minute |
| 8 | `n_used` | u16 | records in min/max/mean (not MISSING, not SUSPECT) |
| 10 | `n_suspect` | u16 | |
| 12 | `n_missing` | u16 | |
| 14 | `n_fake` | u16 | greater than 0 means the row includes synthesized data: label it FAKE everywhere |
| 16 | `min` | f32 | 0 when `n_used` is 0 |
| 20 | `max` | f32 | |
| 24 | `mean` | f32 | |
| 28 | `crc32` | u32 | IEEE CRC-32 of bytes 0-27 |

One DHT record feeds two rows (rh and temp); a light record feeds one. A minute with only bad samples still gets a row, with its counts and zero stats; readers show "no good samples", never 0. A row is only written for a metric that saw at least one record, so a dead sensor leaves a gap, not a row of zeros.

## Files and size

One file per UTC day, `roll-YYYYMMDD.cs370r`, rows appended, no file header. At most 1440 minutes x 3 metrics x 32 B, about 138 KB a day and about 50 MB a year. A torn last row (power cut) is cut off before the next append.

## Bounding disk use

Two independent limits, both run at daemon start and at each UTC day change (`rollup_retain()`):

1. Age: delete day files 365 or more days before today, by the date in the file name (not mtime).
2. Size: if what is left exceeds `CS370_ROLLUP_MAX_BYTES` (default 128 MiB, about 2.5 times a full year), delete more: files dated after today first (only a wrong clock makes those), furthest first, then the oldest.

Worst case on the card: the raw store's 14 days (about 100 MB) plus 128 MiB. The clock caveat from page 3 applies: a Pi with a wrong clock can delete early or late until it steps, but the size cap holds regardless.

## Restart and crashes

`rollup/cursor` holds `<boot_id> <index> <offset>`: the first store record not yet folded into a written row. It is saved durably (temp file, fsync, rename, fsync of the directory) after each batch of rows is written and synced. A crash between those two steps repeats one minute on restart; readers drop duplicates on `(minute_s, metric)`, later copy wins. If the cursor's segment was already deleted by the store's 14-day retention (the rollup was down longer than that), the daemon logs `rollup gap` and continues from the oldest segment that exists; the missing time shows as a gap.

## Reading

`tools/history.py`: `read_rows()` (decode, verify, dedupe, report bad or torn rows) and `history()` (downsample into buckets of N minutes, weighted by sample count, with FAKE counts and explicit gaps). CLI: `python -m tools.history --metric rh --days 30 --step 3600`. `dashboard/api.py` wraps it as `GET /api/history`; the contract and the drawing rules are in `dashboard/README.md`.
