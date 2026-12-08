/*
 * rollup: turns the store's raw segments into the 365-day history
 * (docs/design/08-history.md). It reads $CS370_DATA_DIR/seg-*.cs370
 * read-only, folds each valid record into a per-minute summary, and appends
 * one row per metric per minute to $CS370_DATA_DIR/rollup/roll-YYYYMMDD.cs370r.
 * It sends nothing anywhere and never writes to the store's files.
 *
 * Data flow:
 *   store segments --read--> validate --> minute accumulator --> day file
 *                                               \--> rollup/cursor
 *
 * Restart: rollup/cursor names the first record of the minute still being
 * built (or the next record to read, when no minute is open). A restart
 * re-reads that minute in full, so a minute that spans a restart is never
 * half-summarised. If the daemon dies after writing a row but before saving
 * the cursor, that minute is written again; readers keep the later copy.
 * For the same reason a stop signal does NOT flush the open minute.
 *
 * A minute is written when a record from another minute arrives, or when
 * no record has arrived for CS370_ROLLUP_IDLE_S (90) seconds, so the last
 * minute before the sensors stop still shows up.
 *
 * Records stamped before 2025-01-01 came from a Pi whose clock was not set
 * yet; they are counted ("unclocked") and left out, and retention does not
 * run while the clock is like that, so a 1970 clock can never be mistaken
 * for "every file is from the future".
 *
 * Disk full / write error: once appending a row fails the daemon stops
 * writing for good (state enospc or failed in the heartbeat), the same
 * policy as the store; it keeps running so the supervisor sees it alive.
 *
 * Structure: one thread, a poll() loop over the signal self-pipe with a
 * timeout that is the scan interval. Signals: SIGTERM/SIGINT stop it;
 * SIGUSR1 prints a heartbeat line now.
 * Exit codes: 0 after SIGTERM/SIGINT; 1 on a startup, poll, clock or final
 * cursor-save failure.
 */
#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "record.h"
#include "rollup.h"
#include "rss.h"

/* ------------------------------------------------------------------------
 * 1. Constants and types
 * ---------------------------------------------------------------------- */

#define NS_PER_MS      1000000ull
#define HEARTBEAT_NS   (30ull * 1000000000ull) /* CLAUDE.md: heartbeat within 60 s */
#define SCAN_MS_DEFAULT 2000
#define IDLE_S_DEFAULT  90
#define SCAN_BUDGET     8192 /* records per scan, so signals and heartbeats keep up */
#define READ_BATCH      64
#define DATA_SUBDIR     ".local/share/cs370/data" /* under $HOME when CS370_DATA_DIR is unset */
#define MIN_WALL_S      1735689600u               /* 2025-01-01: earlier means the clock was unset */
#define SECONDS_PER_DAY 86400u
#define REJECT_LOG_MAX  8 /* invalid records logged individually; the rest only counted */

enum rollup_state { ST_OK = 0, ST_FULL, ST_FAILED };

struct rollup {
    char data_dir[PATH_MAX]; /* the store's segments live here */
    char out_dir[PATH_MAX];  /* <data_dir>/rollup */
    uint32_t retention_days; /* CS370_ROLLUP_DAYS */
    uint64_t max_bytes;      /* CS370_ROLLUP_MAX_BYTES */
    uint64_t scan_ns;        /* CS370_ROLLUP_SCAN_MS */
    uint64_t idle_ns;        /* CS370_ROLLUP_IDLE_S */

    struct rollup_cursor read;         /* next record to read; boot_id 0 = none chosen yet */
    struct rollup_cursor minute_start; /* first record of the open minute (valid while acc.open) */
    struct rollup_cursor saved;        /* what rollup/cursor holds now */
    struct rollup_acc acc;
    uint64_t last_add_ns;              /* monotonic time of the last record folded in */
    uint64_t next_scan_ns, next_heartbeat_ns;
    int64_t last_retain_day;           /* UTC day of the last retention sweep, -1 = none yet */
    int clock_warned;                  /* "clock not set" logged once */
    int bad_header_valid;              /* a segment with a bad header is being waited out */
    uint64_t bad_boot;
    uint32_t bad_index;

    enum rollup_state state;
    uint64_t records, rows, rejected, unclocked, gaps;
};

static struct rollup rollup;
static int sig_pipe[2] = {-1, -1};

/* ------------------------------------------------------------------------
 * 2. Small utilities
 * ---------------------------------------------------------------------- */

/* As in the store: CLOCK_MONOTONIC failing means every timer is unreliable,
 * so exit; the cursor on disk is always safe to resume from. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "rollup: clock_gettime: %s, exiting\n", strerror(errno));
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Wall-clock seconds, or 0 if the clock cannot be read or does not fit a
 * u32 (0 is below MIN_WALL_S, so callers treat it as "clock not set"). */
static uint32_t wall_s(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        fprintf(stderr, "rollup: clock_gettime realtime: %s\n", strerror(errno));
        return 0;
    }
    return ts.tv_sec < 0 || (uint64_t)ts.tv_sec > UINT32_MAX ? 0 : (uint32_t)ts.tv_sec;
}

static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "rollup: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

/* mkdir -p with mode 0700 for every directory it creates; the result must
 * be a directory. */
static int make_dirs(char *path)
{
    struct stat st;

    for (char *p = path + 1;; p++) {
        if (*p != '/' && *p != '\0')
            continue;
        char c = *p;
        *p = '\0';
        int rc = mkdir(path, 0700);
        int e = errno;
        *p = c;
        if (rc != 0 && e != EEXIST) {
            fprintf(stderr, "rollup: mkdir %s: %s\n", path, strerror(e));
            errno = e;
            return -1;
        }
        if (c == '\0')
            break;
    }
    if (stat(path, &st) != 0) {
        fprintf(stderr, "rollup: stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        fprintf(stderr, "rollup: %s is not a directory\n", path);
        return -1;
    }
    return 0;
}

/* The store's data dir: $CS370_DATA_DIR, or $HOME/.local/share/cs370/data
 * (src/store/main.c data_dir(), which this must match exactly). */
static int resolve_data_dir(char *buf, size_t len)
{
    const char *env = getenv("CS370_DATA_DIR");
    int n;

    if (env && *env) {
        n = snprintf(buf, len, "%s", env);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            errno = ENOENT;
            fprintf(stderr, "rollup: data dir: neither CS370_DATA_DIR nor HOME is set\n");
            return -1;
        }
        n = snprintf(buf, len, "%s/%s", home, DATA_SUBDIR);
    }
    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        fprintf(stderr, "rollup: data dir: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Parses env as a decimal in [lo, hi] into *out. Unset, empty, malformed or
 * out of range: logs a warning and leaves *out at the default. */
static void env_override_u64(const char *env_name, uint64_t lo, uint64_t hi, uint64_t *out)
{
    const char *env = getenv(env_name);
    unsigned long long v;
    char *end;

    if (!env || !*env)
        return;
    errno = 0;
    v = strtoull(env, &end, 10);
    if (errno != 0 || *end != '\0' || env[0] == '-' || v < lo || v > hi) {
        fprintf(stderr, "rollup: %s=%s is not a number from %" PRIu64 " to %" PRIu64
                        ", using the default\n", env_name, env, lo, hi);
        return;
    }
    *out = v;
}

/* ------------------------------------------------------------------------
 * 3. Signals and status
 * ---------------------------------------------------------------------- */

static void on_signal(int sig)
{
    int e = errno;
    unsigned char b = (unsigned char)sig;

    if (write(sig_pipe[1], &b, 1) < 0) {
        /* pipe full: a wakeup is already pending */
    }
    errno = e;
}

static const char *state_name(enum rollup_state s)
{
    return s == ST_OK ? "ok" : s == ST_FULL ? "enospc" : "failed";
}

/* The liveness line the supervisor and the tests read. */
static void heartbeat(struct rollup *s, uint64_t now)
{
    fprintf(stderr,
            "rollup alive records=%" PRIu64 " rows=%" PRIu64 " rejected=%" PRIu64
            " unclocked=%" PRIu64 " gaps=%" PRIu64 " state=%s segment=seg-%" PRIu64 "-%" PRIu32
            ".cs370 offset=%" PRIu64 " rss_kb=%ld\n",
            s->records, s->rows, s->rejected, s->unclocked, s->gaps, state_name(s->state),
            s->read.boot_id, s->read.index, s->read.offset, cs370_rss_kb());
    s->next_heartbeat_ns = now + HEARTBEAT_NS;
}

/* Drains the signal pipe. Returns 1 if a stop signal arrived. */
static int handle_signals(struct rollup *s, uint64_t now)
{
    unsigned char sigs[16];
    ssize_t n;
    int stop = 0;

    while ((n = read(sig_pipe[0], sigs, sizeof(sigs))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (sigs[i] == SIGUSR1) {
                heartbeat(s, now);
            } else {
                fprintf(stderr, "rollup stopping on signal %d\n", sigs[i]);
                stop = 1;
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        fprintf(stderr, "rollup: read signal pipe: %s\n", strerror(errno));
    return stop;
}

/* ------------------------------------------------------------------------
 * 4. Cursor and rows
 * ---------------------------------------------------------------------- */

/* What the cursor file should hold now: the open minute's first record if a
 * minute is open, else the next record to read. */
static struct rollup_cursor durable_cursor(const struct rollup *s)
{
    return s->acc.open ? s->minute_start : s->read;
}

static int cursor_eq(const struct rollup_cursor *a, const struct rollup_cursor *b)
{
    return a->boot_id == b->boot_id && a->index == b->index && a->offset == b->offset;
}

/* Saves the cursor if it moved. A failure is logged and retried at the next
 * scan: the only cost of a stale cursor is re-reading some records. */
static int save_cursor(struct rollup *s)
{
    struct rollup_cursor c = durable_cursor(s);

    if (cursor_eq(&c, &s->saved))
        return 0;
    if (rollup_cursor_save(s->out_dir, &c) != 0)
        return -1;
    s->saved = c;
    return 0;
}

/* Appends rows to their day file. Any failure stops the daemon's writing
 * for good, as the store does: after a failed write or fdatasync the
 * kernel may have dropped pages, so retrying could claim a row is safe
 * when it is not. */
static int write_rows(struct rollup *s, const struct rollup_row *rows, size_t n)
{
    if (n == 0)
        return 0;
    if (rollup_append(s->out_dir, rows, n) != 0) {
        s->state = errno == ENOSPC ? ST_FULL : ST_FAILED;
        fprintf(stderr, "rollup %s: could not append rows, writing stopped\n",
                s->state == ST_FULL ? "ENOSPC" : "write error");
        return -1;
    }
    s->rows += n;
    return 0;
}

/* Folds one record, found at pos, into the open minute. */
static int fold_record(struct rollup *s, const struct rollup_cursor *pos,
                       const struct cs370_record *r, uint64_t now)
{
    struct rollup_row rows[ROLLUP_METRIC_COUNT];
    int was_open;
    size_t n;

    if (!cs370_record_valid(r)) {
        if (++s->rejected <= REJECT_LOG_MAX)
            fprintf(stderr, "rollup rejected invalid record at seg-%" PRIu64 "-%" PRIu32
                            ".cs370 offset %" PRIu64 "\n", pos->boot_id, pos->index, pos->offset);
        return 0;
    }
    if (r->wall_s < MIN_WALL_S) {
        s->unclocked++;
        return 0;
    }
    was_open = s->acc.open;
    n = rollup_acc_add(&s->acc, r, rows);
    if (n > 0 && write_rows(s, rows, n) != 0)
        return -1;
    if (n > 0 || !was_open)
        s->minute_start = *pos; /* this record opened a new minute */
    s->last_add_ns = now;
    s->records++;
    return 0;
}

/* Writes the open minute if no record has arrived for idle_ns. */
static void flush_idle(struct rollup *s, uint64_t now)
{
    struct rollup_row rows[ROLLUP_METRIC_COUNT];
    size_t n;

    if (s->state != ST_OK || !s->acc.open || now - s->last_add_ns < s->idle_ns)
        return;
    n = rollup_acc_emit(&s->acc, rows);
    write_rows(s, rows, n); /* a failure sets the state; write_rows logged it */
}

/* ------------------------------------------------------------------------
 * 5. Reading the store's segments
 * ---------------------------------------------------------------------- */

static void move_to(struct rollup *s, uint64_t boot_id, uint32_t index)
{
    s->read.boot_id = boot_id;
    s->read.index = index;
    s->read.offset = 0;
    s->bad_header_valid = 0;
}

/* Reads and folds up to SCAN_BUDGET records. Returns 1 if more are waiting
 * (the budget ran out), 0 if caught up or stuck until the next scan.
 *
 * The next-segment check comes BEFORE the read: the store closes a segment
 * completely before it opens the next, so "a later segment exists and this
 * one then reads empty" means this one is finished. Checking after the
 * read could skip records written between the two. */
static int scan(struct rollup *s, uint64_t now)
{
    struct cs370_record buf[READ_BATCH];
    size_t budget = SCAN_BUDGET;

    while (budget > 0 && s->state == ST_OK) {
        uint64_t nb = 0, end;
        uint32_t ni = 0;
        int has_next;
        ssize_t n;

        if (s->read.boot_id == 0) { /* nothing chosen: start at the oldest segment */
            int r = rollup_next_segment(s->data_dir, 0, 0, &nb, &ni);
            if (r <= 0)
                return 0;
            move_to(s, nb, ni);
            continue;
        }
        has_next = rollup_next_segment(s->data_dir, s->read.boot_id, s->read.index, &nb, &ni);
        if (has_next < 0)
            return 0; /* logged; retry at the next scan */
        if (!has_next && s->bad_header_valid && s->bad_boot == s->read.boot_id &&
            s->bad_index == s->read.index)
            return 0; /* already logged; nothing to do until a newer segment appears */

        n = rollup_read_records(s->data_dir, s->read.boot_id, s->read.index, &s->read.offset,
                                buf, READ_BATCH);
        if (n < 0) {
            if (errno == ENOENT) { /* retention removed it before we got there */
                fprintf(stderr, "rollup gap: seg-%" PRIu64 "-%" PRIu32 ".cs370 is gone\n",
                        s->read.boot_id, s->read.index);
                s->gaps++;
                if (has_next)
                    move_to(s, nb, ni);
                else
                    s->read.boot_id = 0; /* start over from whatever segment exists next */
                continue;
            }
            if (errno == EINVAL) { /* bad header; already logged by the reader */
                if (has_next) {
                    move_to(s, nb, ni);
                    continue;
                }
                s->bad_header_valid = 1;
                s->bad_boot = s->read.boot_id;
                s->bad_index = s->read.index;
            }
            return 0; /* other errors were logged by the reader; try again later */
        }
        if (n == 0) {
            if (!has_next)
                return 0; /* caught up */
            move_to(s, nb, ni);
            continue;
        }

        end = s->read.offset;
        for (ssize_t i = 0; i < n; i++) {
            struct rollup_cursor pos = {s->read.boot_id, s->read.index,
                                        end - (uint64_t)(n - i) * CS370_RECORD_SIZE};
            if (fold_record(s, &pos, &buf[i], now) != 0)
                return 0;
        }
        budget = budget > (size_t)n ? budget - (size_t)n : 0;
    }
    return budget == 0 && s->state == ST_OK;
}

/* ------------------------------------------------------------------------
 * 6. Retention
 * ---------------------------------------------------------------------- */

/* Runs rollup_retain() at startup and whenever the UTC day changes. Skipped
 * while the wall clock is not set: with a 1970 clock every real file would
 * look like it came from the future. */
static void maybe_retain(struct rollup *s)
{
    uint32_t now = wall_s();
    int64_t day;

    if (now < MIN_WALL_S) {
        if (!s->clock_warned) {
            fprintf(stderr, "rollup: wall clock not set, retention skipped until it is\n");
            s->clock_warned = 1;
        }
        return;
    }
    day = now / SECONDS_PER_DAY;
    if (day == s->last_retain_day)
        return;
    s->last_retain_day = day;
    rollup_retain(s->out_dir, now, s->retention_days, s->max_bytes); /* logs its own failures */
}

/* ------------------------------------------------------------------------
 * 7. Poll loop
 * ---------------------------------------------------------------------- */

static int poll_timeout_ms(const struct rollup *s, int more, uint64_t now)
{
    uint64_t next = s->next_scan_ns;

    if (more)
        return 0;
    if (s->next_heartbeat_ns < next)
        next = s->next_heartbeat_ns;
    if (next <= now)
        return 0;
    uint64_t ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* Serves until a stop signal (returns 0) or a poll failure (returns 1). */
static int rollup_run(struct rollup *s)
{
    struct pollfd pfd = {.fd = sig_pipe[0], .events = POLLIN};
    uint64_t now = now_ns();
    int more = 0;

    fprintf(stderr, "rollup start data=%s out=%s cursor=seg-%" PRIu64 "-%" PRIu32
                    ".cs370@%" PRIu64 "\n",
            s->data_dir, s->out_dir, s->read.boot_id, s->read.index, s->read.offset);
    heartbeat(s, now);
    s->next_scan_ns = now;

    for (;;) {
        int rc = poll(&pfd, 1, poll_timeout_ms(s, more, now_ns()));

        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "rollup: poll: %s\n", strerror(errno));
            return 1;
        }
        now = now_ns();
        if ((pfd.revents & POLLIN) && handle_signals(s, now))
            break;
        if (now >= s->next_scan_ns || more) {
            maybe_retain(s);
            more = s->state == ST_OK ? scan(s, now) : 0;
            flush_idle(s, now);
            if (s->state == ST_OK)
                save_cursor(s); /* failures are logged and retried next scan */
            s->next_scan_ns = now + s->scan_ns;
        }
        if (now >= s->next_heartbeat_ns)
            heartbeat(s, now);
    }
    return 0;
}

/* ------------------------------------------------------------------------
 * 8. Lifecycle
 * ---------------------------------------------------------------------- */

/* Puts s in its start state and resolves the directories and settings.
 * Creates the rollup dir; opens no fds. */
static int rollup_init(struct rollup *s)
{
    uint64_t days = ROLLUP_DAYS_DEFAULT, max_bytes = ROLLUP_MAX_BYTES_DEFAULT;
    uint64_t scan_ms = SCAN_MS_DEFAULT, idle_s = IDLE_S_DEFAULT;

    memset(s, 0, sizeof(*s));
    rollup_acc_init(&s->acc);
    s->last_retain_day = -1;
    env_override_u64("CS370_ROLLUP_DAYS", 1, 36500, &days);
    env_override_u64("CS370_ROLLUP_MAX_BYTES", 1, (uint64_t)INT64_MAX, &max_bytes);
    env_override_u64("CS370_ROLLUP_SCAN_MS", 10, 60000, &scan_ms);
    env_override_u64("CS370_ROLLUP_IDLE_S", 1, 3600, &idle_s);
    s->retention_days = (uint32_t)days;
    s->max_bytes = max_bytes;
    s->scan_ns = scan_ms * NS_PER_MS;
    s->idle_ns = idle_s * 1000000000ull;

    if (resolve_data_dir(s->data_dir, sizeof(s->data_dir)) != 0 ||
        make_dirs(s->data_dir) != 0)
        return -1;
    if (snprintf(s->out_dir, sizeof(s->out_dir), "%s/%s", s->data_dir, ROLLUP_SUBDIR) >=
        (int)sizeof(s->out_dir)) {
        errno = ENAMETOOLONG;
        fprintf(stderr, "rollup: rollup dir: %s\n", strerror(errno));
        return -1;
    }
    return make_dirs(s->out_dir);
}

/* Loads the cursor. One that cannot be read or parsed is logged and the
 * daemon starts from the oldest segment: that only re-derives rows the
 * reader already deduplicates, whereas exiting would crash-loop under a
 * supervisor forever. */
static void load_cursor(struct rollup *s)
{
    struct rollup_cursor c;

    if (rollup_cursor_load(s->out_dir, &c) != 0 || c.offset % CS370_RECORD_SIZE != 0) {
        fprintf(stderr, "rollup: cursor unusable, starting from the oldest segment\n");
        memset(&c, 0, sizeof(c));
    }
    s->read = c;
    s->saved = c;
}

static int install_signals(void)
{
    struct sigaction sa;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "rollup: pipe2: %s\n", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "rollup: sigaction: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Saves the cursor one last time (the open minute is deliberately NOT
 * written; the next start re-reads it, see the header comment) and closes
 * the signal pipe. Returns the exit status and logs it last. */
static int rollup_shutdown(struct rollup *s, int status)
{
    if (s->state == ST_OK && s->out_dir[0] && save_cursor(s) != 0 && status == 0)
        status = 1;
    close_fd(&sig_pipe[0], "signal pipe");
    close_fd(&sig_pipe[1], "signal pipe");
    fprintf(stderr, "rollup exit status=%d records=%" PRIu64 " rows=%" PRIu64
                    " rejected=%" PRIu64 "\n",
            status, s->records, s->rows, s->rejected);
    return status;
}

/* init -> signals -> cursor -> retention -> serve -> shutdown; cleanup runs on every path. */
int main(void)
{
    struct rollup *s = &rollup;
    int status = 1;

    if (rollup_init(s) != 0 || install_signals() != 0)
        goto out;
    load_cursor(s);
    status = rollup_run(s);

out:
    return rollup_shutdown(s, status);
}
