#ifndef CS370_ROLLUP_H
#define CS370_ROLLUP_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "record.h"

/*
 * Rollup: the 365-day history log (docs/design/08-history.md).
 *
 * The store keeps raw 32-byte records for 14 days. The rollup daemon reads
 * those segments (read-only; it never touches the store's files) and writes
 * one 32-byte summary row per metric per wall-clock minute into
 * <data_dir>/rollup/roll-YYYYMMDD.cs370r, one file per UTC day. A year of
 * rows is about 50 MB, so the dashboard can chart months without scanning
 * gigabytes of raw records.
 *
 * Disk use is bounded twice: rollup_retain() deletes day files older than
 * max_days (by the date in the file name) and then, if the directory is
 * still over max_bytes, deletes files until it is not.
 *
 * Every function logs its own failures to stderr ("rollup: ..."), returns
 * -1 with errno set, and leaves nothing half-written that a later call
 * would misread.
 */

#define ROLLUP_DAYS_DEFAULT      365u
#define ROLLUP_MAX_BYTES_DEFAULT (128ull * 1024 * 1024)
#define ROLLUP_SUBDIR            "rollup"
#define ROLLUP_SEG_HEADER_SIZE   32u /* sizeof(struct seglog_header), src/store/seglog.h */

enum rollup_metric {
    ROLLUP_RH    = 0, /* %RH, from DHT records */
    ROLLUP_TEMP  = 1, /* degC, from DHT records */
    ROLLUP_LUX   = 2, /* lux, from LIGHT records */
    ROLLUP_METRIC_COUNT = 3,
};

/*
 * One minute of one metric. Same conventions as struct cs370_record:
 * little-endian, no padding, CRC of the preceding 28 bytes last.
 * min/max/mean cover only the n_used samples (not MISSING, not SUSPECT) and
 * are 0 when n_used == 0. n_fake > 0 means the row includes synthesized data
 * and must be labeled FAKE wherever it is shown.
 */
struct rollup_row {
    uint32_t minute_s;  /* wall-clock unix seconds, multiple of 60; advisory (clock can jump) */
    uint8_t  metric;    /* enum rollup_metric */
    uint8_t  reserved0; /* must be zero */
    uint16_t n_total;   /* records seen this minute (saturates at 65535) */
    uint16_t n_used;    /* records in min/max/mean */
    uint16_t n_suspect;
    uint16_t n_missing;
    uint16_t n_fake;
    float    min;
    float    max;
    float    mean;
    uint32_t crc32;     /* crc32_of(this row, offsetof(crc32)) */
};

#define ROLLUP_ROW_SIZE 32

_Static_assert(sizeof(struct rollup_row) == ROLLUP_ROW_SIZE, "rollup_row must be 32 bytes");
_Static_assert(offsetof(struct rollup_row, crc32) == ROLLUP_ROW_SIZE - 4,
               "crc32 must be the last 4 bytes");

/* Zeroes reserved0 and computes the CRC. */
void rollup_row_seal(struct rollup_row *row);

/* 1 if the CRC matches, metric is known, reserved0 is zero, minute_s is a
 * multiple of 60, the counts add up (n_used + n_suspect + n_missing <=
 * n_total, n_fake <= n_total) and min/max/mean are finite; 0 otherwise. */
int rollup_row_valid(const struct rollup_row *row);

/* Per-metric running totals for the minute being built. */
struct rollup_stat {
    uint32_t n_total, n_used, n_suspect, n_missing, n_fake;
    double   min, max, sum;
};

/* The minute currently being accumulated, across all metrics. */
struct rollup_acc {
    int      open;     /* 0 until the first record of a minute arrives */
    uint32_t minute_s; /* valid while open */
    struct rollup_stat stat[ROLLUP_METRIC_COUNT];
};

void rollup_acc_init(struct rollup_acc *a);

/* Closes the open minute: writes one sealed row per metric that saw at
 * least one record into rows (in metric order), returns how many, and
 * leaves a closed. Returns 0 if nothing was open. */
size_t rollup_acc_emit(struct rollup_acc *a, struct rollup_row rows[ROLLUP_METRIC_COUNT]);

/* Adds r (the caller has checked cs370_record_valid()). If r belongs to a
 * different minute than the open one -- later, or earlier after a clock
 * step back -- the open minute is emitted into rows first and r starts a
 * new one. Returns the number of rows emitted (0 if none). MISSING and
 * SUSPECT records are counted but kept out of min/max/mean; FAKE records
 * are counted in n_fake and otherwise treated normally. */
size_t rollup_acc_add(struct rollup_acc *a, const struct cs370_record *r,
                      struct rollup_row rows[ROLLUP_METRIC_COUNT]);

/* "roll-YYYYMMDD.cs370r" for the UTC day holding wall_s. */
int rollup_day_name(uint32_t wall_s, char *buf, size_t len);

/* Days since 1970-01-01 for a "roll-YYYYMMDD.cs370r" name, or -1 if name
 * is not one (wrong shape, impossible date). */
int64_t rollup_name_day(const char *name);

/* Appends n rows (all from the same minute, so the same day) to their day
 * file in dir, creating it (and fsyncing dir) if needed, then fdatasyncs.
 * A write that fails part-way is truncated back to the last whole row. */
int rollup_append(const char *dir, const struct rollup_row *rows, size_t n);

/* Bounds disk use. First deletes every roll-*.cs370r whose day is
 * max_days or more before the UTC day of now_wall_s. Then, while the
 * remaining files total more than max_bytes, deletes one more: dated
 * after today first (only a wrong clock makes those; furthest first),
 * then the oldest. Other files are left alone. Logs "rollup retention
 * deleted <name>" per file. Keeps going past a single failure but
 * returns -1 if any step failed; otherwise the number of files deleted. */
int rollup_retain(const char *dir, uint32_t now_wall_s, uint32_t max_days, uint64_t max_bytes);

/* Where the daemon has read up to in the store's segments: the first
 * record not yet folded into an emitted row. boot_id 0 means "nothing read
 * yet; start at the oldest segment". */
struct rollup_cursor {
    uint64_t boot_id;
    uint32_t index;
    uint64_t offset; /* byte offset in seg-<boot_id>-<index>.cs370 */
};

/* Reads <dir>/cursor. A missing file gives the zero cursor and returns 0;
 * a file that does not hold "<boot_id> <index> <offset>" fails EINVAL. */
int rollup_cursor_load(const char *dir, struct rollup_cursor *c);

/* Writes <dir>/cursor durably: temp file, fsync, rename, fsync dir. */
int rollup_cursor_save(const char *dir, const struct rollup_cursor *c);

/* Parses "seg-<boot_id>-<index>.cs370". 0 on a match, -1 otherwise. */
int rollup_parse_seg_name(const char *name, uint64_t *boot_id, uint32_t *index);

/* Finds the segment in seg_dir with the smallest (boot_id, index) strictly
 * after (boot_id, index); pass (0, 0) for the oldest. Returns 1 and fills
 * *nb, *ni if found, 0 if none, -1 on a directory error. */
int rollup_next_segment(const char *seg_dir, uint64_t boot_id, uint32_t index,
                        uint64_t *nb, uint32_t *ni);

/* Reads up to max whole records from seg-<boot_id>-<index>.cs370 starting
 * at *offset into out, unvalidated (the caller runs cs370_record_valid() on
 * each). An *offset below the header is moved past it after checking the
 * header's magic, version and CRC; a bad header fails EINVAL so the caller
 * can skip the segment. A trailing partial record is left for later (the
 * store may be mid-write). Returns the number read (0 at the current end)
 * and advances *offset by that many records; -1 on error (ENOENT if the
 * segment is gone). */
ssize_t rollup_read_records(const char *seg_dir, uint64_t boot_id, uint32_t index,
                            uint64_t *offset, struct cs370_record *out, size_t max);

#endif
