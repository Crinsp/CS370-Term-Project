#ifndef CS370_STORE_SEGLOG_H
#define CS370_STORE_SEGLOG_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "record.h"

/*
 * Append side of the store's segment log (docs/DESIGN.md section 4).
 *
 * Layout: <data_dir>/seg-<boot_id>-<index>.cs370 is a 32-byte header followed
 * by 32-byte records. Every store start takes a fresh boot_id from the
 * persisted counter <data_dir>/boot_id and opens index 0, after
 * seglog_recover() repairs the previous boot's segment if a power cut tore
 * it. seglog_rotate() opens index + 1 under the same boot_id once the
 * current segment reaches SEGLOG_MAX_BYTES_DEFAULT; seglog_retain() deletes
 * segments older than RETENTION_SECONDS_DEFAULT so disk use stays bounded.
 *
 * Durability: records are written one write() each and made durable with
 * fdatasync() every SEGLOG_SYNC_EVERY records or SEGLOG_SYNC_NS after the
 * oldest unsynced record, whichever comes first. The caller drives the
 * timer: seglog_append() takes the current monotonic time and
 * seglog_sync_due() says when the deadline has passed.
 *
 * Failure policy: once a write or fdatasync fails, the log stops for good
 * (state FULL for ENOSPC, FAILED for anything else) and refuses every later
 * append. A failed fdatasync is never retried: after one, the kernel may
 * have dropped the dirty pages and a second call can report success for
 * data that is gone. A write that fails part-way through a record is
 * truncated back to the last whole record, so the file never holds a torn
 * record while the process keeps running.
 *
 * Every function logs its own failures to stderr ("store ..."), returns -1
 * with errno set, and leaves the struct safe to close.
 */

#define SEGLOG_SYNC_EVERY 13                     /* records; DESIGN.md section 4 */
#define SEGLOG_SYNC_NS    (5ull * 1000000000ull) /* max age of an unsynced record */

/* Rotation and retention defaults (DESIGN.md section 4); both are
 * overridable (CS370_SEGLOG_MAX_BYTES, CS370_RETENTION_DAYS) so tests don't
 * have to write 8 MiB or wait 14 days. */
#define SEGLOG_MAX_BYTES_DEFAULT  (8ull * 1024 * 1024)
#define RETENTION_DAYS_DEFAULT    14
#define RETENTION_SECONDS_DEFAULT (RETENTION_DAYS_DEFAULT * 24ull * 3600ull)

#define SEGLOG_MAGIC   "CS370SEG" /* 8 bytes, no terminator stored */
#define SEGLOG_VERSION 1u

/* Segment header. Same conventions as struct cs370_record: little-endian,
 * no padding, CRC of the preceding 28 bytes last. */
struct seglog_header {
    char     magic[8];    /* SEGLOG_MAGIC */
    uint64_t boot_id;     /* the store start that opened this segment */
    uint64_t boot_wall_s; /* unix seconds at open, advisory only */
    uint32_t version;     /* SEGLOG_VERSION */
    uint32_t crc32;       /* crc32_of(this header, offsetof(crc32)) */
};

_Static_assert(sizeof(struct seglog_header) == 32, "segment header must be 32 bytes");
_Static_assert(offsetof(struct seglog_header, crc32) == 28, "crc32 must be the last 4 bytes");

enum seglog_state {
    SEGLOG_OK = 0,
    SEGLOG_FULL,   /* ENOSPC: appends stopped */
    SEGLOG_FAILED, /* any other write/fdatasync error: appends stopped */
};

struct seglog {
    int fd;                     /* segment, or -1 */
    enum seglog_state state;
    int err;                    /* errno that stopped the log, 0 while OK */
    off_t size;                 /* bytes of whole header + records in the file */
    unsigned unsynced;          /* records written since the last fdatasync */
    uint64_t first_unsynced_ns; /* monotonic time of the oldest unsynced record */
    uint64_t appended;          /* records written since seglog_open(), across rotations */
    uint64_t boot_id;           /* this boot's id, for seglog_rotate() to reuse */
    uint32_t index;             /* current segment's index within boot_id */
};

/* Puts l in its closed state (fd -1, OK, counters zero). */
void seglog_init(struct seglog *l);

/* Reads the counter in <dir>/boot_id (0 if the file does not exist), stores
 * counter + 1 back durably (temp file, fsync, rename, fsync dir) and returns
 * the new value in *out. A file that does not hold a decimal number fails
 * with EINVAL. */
int seglog_next_boot_id(const char *dir, uint64_t *out);

/* Creates <dir>/seg-<boot_id>-0.cs370 (it must not exist yet), writes and
 * syncs the header, fsyncs dir so the new name survives a power cut, and
 * attaches it. Resets l (including appended) via seglog_init(), so this is
 * only for a fresh boot, never for rotation (seglog_rotate() keeps the
 * struct's cumulative counters). If this fails with ENOSPC, l is left in
 * state FULL. The file name is written into name (may be NULL). */
int seglog_open(struct seglog *l, const char *dir, uint64_t boot_id, uint64_t wall_s,
                char *name, size_t name_len);

/* 1 if the current segment has reached max_bytes and should be rotated
 * before the next append; 0 otherwise (including when the log has already
 * stopped, since a stopped log refuses appends regardless). */
int seglog_should_rotate(const struct seglog *l, off_t max_bytes);

/* Closes the current segment (final sync) and opens the next index under
 * the same boot_id: <dir>/seg-<boot_id>-<index + 1>.cs370. Unlike
 * seglog_open(), l->appended is preserved across the call, since it counts
 * records for this boot, not this file. Leaves l closed (fd -1) on
 * failure, same ENOSPC-vs-other-error state as seglog_open(). The new
 * file's name is written into name (may be NULL). */
int seglog_rotate(struct seglog *l, const char *dir, uint64_t wall_s, char *name,
                  size_t name_len);

/* Repairs a torn tail from a power cut (docs/DESIGN.md section 4): walks
 * backward from prev_boot_id for the nearest boot_id that actually has a
 * segment (a boot can bump the boot_id counter and then die before ever
 * creating its segment, which would otherwise leave the real previous
 * segment, further back, permanently unrepaired), and within it, the
 * highest-indexed <dir>/seg-<id>-<n>.cs370 that exists (only the *last*
 * segment of a boot can be torn; rotation closes and fully syncs every
 * one before it). Verifies the length and CRC of each record in it after
 * the header, and truncates (with an fdatasync) at the first one that is
 * short or fails its CRC. Logs "store recover truncated <bytes>" only
 * when it cuts anything.
 *
 * A no-op, not an error, if no such segment exists at all: this is the
 * first boot ever, or no boot back to boot_id 1 ever got as far as
 * creating one. A header that fails its own magic/version/CRC check is
 * left untouched and logged instead of scanned: with no reliable record
 * boundary to start from, truncating would risk cutting good data (and,
 * unlike a missing file, this does not continue the backward search; the
 * segment that exists but cannot be trusted is not the same as one that
 * was never created). Returns -1 only when a syscall
 * (open/fstat/read/ftruncate/fdatasync) fails outright, with the file left
 * as found; the caller treats this as advisory, not fatal. */
int seglog_recover(const char *dir, uint64_t prev_boot_id);

/* Takes ownership of fd, an fd opened O_WRONLY|O_APPEND whose current size
 * is a whole number of records past the header. seglog_open() uses it;
 * tests use it to point the log at /dev/full. Fails (fd not taken) if
 * fstat fails. */
int seglog_attach(struct seglog *l, int fd);

/* Appends r (the caller has validated it). now is CLOCK_MONOTONIC ns.
 * Syncs when SEGLOG_SYNC_EVERY records are pending. Returns 0, or -1 when
 * the record was not stored: the log has stopped (state FULL or FAILED;
 * the transition is logged once, as "store ENOSPC" or "store write error"). */
int seglog_append(struct seglog *l, const struct cs370_record *r, uint64_t now);

/* 1 if unsynced records exist and the oldest is SEGLOG_SYNC_NS old. */
int seglog_sync_due(const struct seglog *l, uint64_t now);

/* Monotonic time at which seglog_sync_due() turns true, or UINT64_MAX if
 * nothing is pending (for the caller's poll timeout). */
uint64_t seglog_sync_deadline(const struct seglog *l);

/* fdatasync if records are pending and the log is OK; no-op otherwise.
 * A failure stops the log (see above). */
int seglog_sync(struct seglog *l);

/* Final sync (if OK) and close. Returns -1 if either failed. Safe to call
 * on a closed log. */
int seglog_close(struct seglog *l);

/* Bounds disk use (docs/DESIGN.md section 4): deletes every
 * <dir>/seg-<id>-<n>.cs370 older than max_age_s, by file mtime, as of
 * now_wall_s. keep_name (the segment currently being written to, or NULL)
 * is never deleted regardless of its age. now_wall_s and max_age_s are
 * both plain parameters, not read from the clock internally, so tests can
 * inject any "now" and threshold without writing 8 MiB or waiting 14 days.
 * Logs "store retention deleted <name>" per file removed. A file that does
 * not match the seg-<id>-<n>.cs370 pattern (boot_id, boot_id.tmp, ...) is
 * left alone. A single file's stat/unlink failure, or a readdir() failure
 * partway through the scan, is logged and the sweep continues past it
 * rather than stopping, but still makes the overall return -1 (as does a
 * directory that could not be opened at all), so the caller can tell the
 * sweep was not fully clean even though it kept going; treat this as
 * advisory, not fatal. */
int seglog_retain(const char *dir, uint64_t now_wall_s, uint64_t max_age_s,
                  const char *keep_name);

const char *seglog_state_name(enum seglog_state s);

#endif
