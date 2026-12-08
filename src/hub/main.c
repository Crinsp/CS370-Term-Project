/*
 * hub: accepts sensord clients on $CS370_RUN_DIR/hub.sock, validates every
 * record, and forwards the valid ones to the store on store.sock, holding up
 * to 256 records while the store is down (docs/DESIGN.md section 1, IPC
 * contract). Once a second it also replaces $CS370_RUN_DIR/status.json with
 * each source's LIVE/STALE/DEAD state, last value, age and FAKE/SUSPECT
 * flags (docs/design/01-architecture.md, "Liveness (hub), per source").
 *
 * Data flow:
 *   sensord clients --hub.sock--> validate --> bounded queue --store.sock--> store
 * Invalid records (bad CRC, unknown source, wrong size) are counted and logged
 * and never reach the queue. The queue keeps the newest 256 records and drops
 * the oldest when the store stays away (see queue.h); a record leaves it only
 * after its send() succeeded.
 *
 * Structure: one thread, one poll() loop. The pollfds are, in order: the
 * signal self-pipe, the listener, the store connection (when up), then every
 * connected client. The listener, every accepted client and the store
 * connection are all non-blocking, so no single peer can stall the loop;
 * a blocked recv() or send() here would stop the heartbeat, the store
 * reconnect timer and signal handling together.
 *
 * Signals: SIGTERM/SIGINT stop it; SIGUSR1 prints a heartbeat line now.
 * Exit codes: 0 after SIGTERM/SIGINT, 1 on a startup, poll or clock failure
 * (including POLLNVAL on the signal pipe or listener).
 *
 * File layout (each section only uses what is defined above it):
 *   1. constants and types   4. status logging        7. poll loop
 *   2. small utilities       5. store link            8. lifecycle and main()
 *   3. signals               6. clients
 */
#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "queue.h"
#include "record.h"
#include "rss.h"

/* ------------------------------------------------------------------------
 * 1. Constants and types
 * ---------------------------------------------------------------------- */

#define MAX_CLIENTS  8
#define NS_PER_MS    1000000ull
#define HEARTBEAT_NS (30ull * 1000000000ull) /* CLAUDE.md: heartbeat within 60 s */
#define DROP_LOG_NS  (10ull * 1000000000ull) /* at most one drop line per 10 s */
/* A store connection must survive this long before a loss resets the retry
 * backoff. Longer than any crash-loop cycle we expect, shorter than the 60 s
 * heartbeat deadline. */
#define STORE_HEALTHY_NS (10ull * 1000000000ull)
/* How long the listener is left out of the pollset after accept() fails for
 * lack of fds or memory (issue #43). The pending connection waits in the
 * backlog meanwhile. */
#define ACCEPT_PAUSE_NS  (1000ull * NS_PER_MS)
/* Reject logging and misbehaving clients (issue #41): at most
 * REJECT_LOG_BURST reject lines per REJECT_LOG_NS window, the rest counted
 * and summed up in one line when the window ends; a client that sends
 * REJECT_CLOSE_AFTER invalid messages in a row is disconnected. */
#define REJECT_LOG_NS      (10ull * 1000000000ull)
#define REJECT_LOG_BURST   8
#define REJECT_CLOSE_AFTER 16

/* Liveness defaults (docs/design/01-architecture.md): LIVE is a valid,
 * non-MISSING sample within 3 sample periods; DEAD is no valid sample for
 * 60 s regardless of source. Each is a bounded env override (same idiom as
 * src/store/main.c's CS370_RETENTION_DAYS) so tests do not wait 6 s/60 s of
 * real time for a transition. */
#define DEAD_NS_DEFAULT                (60ull * 1000000000ull)
#define DHT_SAMPLE_PERIOD_NS_DEFAULT   (2ull * 1000000000ull)
#define LIGHT_SAMPLE_PERIOD_NS_DEFAULT (500ull * NS_PER_MS)
#define LIVE_PERIODS                   3
/* status.json is replaced once a second by default (docs/design/
 * 01-architecture.md); CS370_HUB_STATUS_WRITE_NS overrides it so a test can
 * shrink it along with the LIVE/DEAD thresholds below -- otherwise a write
 * could land up to a second after a tiny test threshold already passed,
 * making the transition unobservable. */
#define STATUS_WRITE_NS (1000ull * NS_PER_MS)
/* Worst case is two source objects (state/suspect/fake/age_s/value, the
 * longest being a STALE DHT entry with a 10-digit age) plus the envelope,
 * well under 400 bytes; 1024 leaves generous headroom. */
#define STATUS_JSON_BUFSZ 1024

/* Fixed pollfd slots; the store (when connected) and the clients follow. */
enum { SLOT_SIG, SLOT_LISTEN, SLOT_FIRST_DYNAMIC };
#define POLL_MAX (SLOT_FIRST_DYNAMIC + 1 + MAX_CLIENTS)

enum liveness { LIVE, STALE, DEAD };

/* The most recent valid, non-MISSING sample for one source, plus the fields
 * status.json needs. last_good_ns == 0 means never (its age_s is null; a
 * real sample always has mono_ns > 0 on this system's boot time). Fields not
 * meaningful for the source are left at their zero default and never read. */
struct source_state {
    uint64_t last_good_ns; /* CLOCK_MONOTONIC when it arrived */
    int16_t  temp_c;       /* DHT only, degC x10 */
    uint16_t rh;           /* DHT only, %RH x10 */
    float    lux;          /* LIGHT only */
    uint8_t  flags;        /* FAKE/SUSPECT bits of that sample */
};

/* All hub state. Every fd field is -1 when unset, so cleanup can close
 * whatever exists without tracking how far startup got. */
struct hub {
    int lfd;                     /* listener on hub.sock (non-blocking) */
    int clients[MAX_CLIENTS];    /* accepted sensord connections (non-blocking);
                                  * index is a stable slot, -1 = free */
    int store_fd;                /* connection to store.sock (non-blocking), or -1 */
    struct hub_queue q;          /* valid records waiting for the store */
    struct cs370_backoff backoff;
    uint64_t next_connect_ns;    /* earliest next store connect attempt (monotonic) */
    uint64_t store_connected_ns; /* when store_fd was opened; used by store_lost() to
                                  * decide whether the connection was healthy */
    uint64_t next_heartbeat_ns;  /* when the next periodic heartbeat is due */
    uint64_t last_drop_log_ns;   /* when the drop total was last logged */
    uint64_t logged_dropped;     /* the drop total that line reported */
    uint64_t rejected;           /* invalid records seen since start */
    uint32_t bad_streak[MAX_CLIENTS]; /* consecutive rejects per client slot */
    int last_source[MAX_CLIENTS]; /* source of the slot's last valid record, -1 = none */
    uint64_t reject_window_ns;   /* start of the current reject log window */
    uint32_t reject_lines;       /* reject lines printed in it; 0 = no window */
    uint64_t reject_suppressed;  /* rejects in it not printed */
    uint64_t accept_resume_ns;   /* listener left out of poll until then; 0 = polled */
    int accept_paused;           /* accept() is failing for lack of resources */
    struct source_state sources[CS370_SOURCE_COUNT];
    enum liveness logged_state[CS370_SOURCE_COUNT]; /* last state log_state_change printed */
    int state_known[CS370_SOURCE_COUNT]; /* 0 until the first tick records one */
    uint64_t next_status_ns;     /* when status.json is next due */
    uint64_t status_write_ns;    /* how often it is rewritten */
    uint64_t dead_ns;            /* DEAD threshold, both sources */
    uint64_t sample_period_ns[CS370_SOURCE_COUNT]; /* LIVE window is 3x this */
    char run_dir[PATH_MAX];
    char hub_path[PATH_MAX];
    char store_path[PATH_MAX];
};

/* One poll() round: which pollfd is the store and which slot each client
 * pollfd belongs to. Rebuilt before every poll() because fds come and go. */
struct pollset {
    struct pollfd pfd[POLL_MAX];
    int slot_at[POLL_MAX]; /* pfd index -> h->clients[] index (client entries only) */
    int nfds;
    int store_idx; /* -1 when the store is not connected */
    int first_client;
};

static struct hub hub; /* static: the queue is 8 KiB */
static int sig_pipe[2] = {-1, -1};

/* ------------------------------------------------------------------------
 * 2. Small utilities
 * ---------------------------------------------------------------------- */

/* CLOCK_MONOTONIC cannot fail on Linux with a valid pointer, so a failure
 * means something is badly wrong; every timer depends on it, so exit rather
 * than run on a bogus time. The kernel closes our fds, and the next start's
 * cs370_listen() removes the stale hub.sock. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "hub: clock_gettime: %s, exiting\n", strerror(errno));
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Closes *fd if it is open and sets it to -1, so a second call is harmless.
 * A failing close() is logged (what names the fd's role); there is nothing
 * else to do about it. */
static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "hub: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

/* Adds O_NONBLOCK to fd. Returns 0, or -1 after logging the fcntl error; the
 * caller decides whether that is fatal (startup) or just costs one peer. */
static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        fprintf(stderr, "hub: fcntl O_NONBLOCK: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Parses env as a decimal in [1, max] into *out. Unset, empty, zero,
 * malformed or over max: logs a warning and leaves *out at the default, same
 * idiom as src/store/main.c's env_override_u64 (here max guards the x3 LIVE
 * window and the now+value additions from wrapping). */
static void env_override_u64(const char *env_name, uint64_t max, uint64_t *out)
{
    const char *env = getenv(env_name);
    unsigned long long v;
    char *end;

    if (!env || !*env)
        return;
    errno = 0;
    v = strtoull(env, &end, 10);
    if (errno != 0 || *end != '\0' || v == 0 || v > max) {
        fprintf(stderr, "hub: %s=%s is not a number from 1 to %" PRIu64 ", using the default\n",
                env_name, env, max);
        return;
    }
    *out = v;
}

/* ------------------------------------------------------------------------
 * 3. Signals
 * ---------------------------------------------------------------------- */

/* Self-pipe: the handler only writes one byte, the poll loop does the rest. */
static void on_signal(int sig)
{
    int e = errno;
    unsigned char b = (unsigned char)sig;

    /* Nonblocking; if the pipe is full a wakeup is already pending. */
    if (write(sig_pipe[1], &b, 1) < 0) {
        /* nothing async-signal-safe left to do */
    }
    errno = e;
}

/* ------------------------------------------------------------------------
 * 4. Status logging
 * ---------------------------------------------------------------------- */

/* Logs the drop total, at most once per DROP_LOG_NS unless forced. Does
 * nothing when the total has not changed since the last line. The first drop
 * after a quiet period is logged at once; "force" is used on store reconnect
 * so the final total is always reported. */
static void log_drops(struct hub *h, uint64_t now, int force)
{
    if (h->q.dropped == h->logged_dropped)
        return;
    if (!force && h->logged_dropped && now - h->last_drop_log_ns < DROP_LOG_NS)
        return;
    fprintf(stderr, "hub store drop n=%" PRIu64 "\n", h->q.dropped);
    h->logged_dropped = h->q.dropped;
    h->last_drop_log_ns = now;
}

/* Ends the reject log window once REJECT_LOG_NS has passed since it opened,
 * first printing how many reject lines it held back (if any). Called before
 * each reject and from the poll loop's timers, so the summary appears on time
 * even if the rejects stop. */
static void end_reject_window(struct hub *h, uint64_t now)
{
    if (h->reject_lines == 0 || now - h->reject_window_ns < REJECT_LOG_NS)
        return;
    if (h->reject_suppressed)
        fprintf(stderr, "hub reject suppressed n=%" PRIu64 " in last %llu s\n",
                h->reject_suppressed, REJECT_LOG_NS / 1000000000ull);
    h->reject_suppressed = 0;
    h->reject_lines = 0;
}

/* Logs a pending drop total once DROP_LOG_NS has passed since the last drop
 * line, so the final total of a burst shows up within 10 s instead of waiting
 * for the store to return or for the next heartbeat (issue #44). Called from
 * the poll loop's timers. */
static void log_drops_due(struct hub *h, uint64_t now)
{
    if (h->q.dropped != h->logged_dropped &&
        now - h->last_drop_log_ns >= DROP_LOG_NS)
        log_drops(h, now, 0);
}

/* Prints the liveness line the supervisor and the tests look for (client
 * count, queue depth, drop and reject totals, store up/down) and schedules
 * the next periodic one. Runs every HEARTBEAT_NS, at startup, and on SIGUSR1,
 * which also pushes the next periodic heartbeat back. */
static void heartbeat(struct hub *h, uint64_t now)
{
    int clients = 0;

    for (int i = 0; i < MAX_CLIENTS; i++)
        clients += h->clients[i] >= 0;
    fprintf(stderr,
            "hub alive clients=%d queued=%zu dropped=%" PRIu64 " rejected=%" PRIu64
            " store=%s rss_kb=%ld\n",
            clients, h->q.len, h->q.dropped, h->rejected,
            h->store_fd >= 0 ? "up" : "down", cs370_rss_kb());
    h->next_heartbeat_ns = now + HEARTBEAT_NS;
}

/* Drains the signal pipe. Returns 1 if a stop signal arrived. SIGUSR1
 * prints a heartbeat (handy on the Pi, and lets tests read the hub's state
 * without sleeping). Any other byte is a stop signal (SIGTERM/SIGINT) and is
 * logged. The read ends on EAGAIN (pipe empty); any other read error is
 * logged and the loop carries on, since the pipe is only a wakeup channel. */
static int handle_signals(struct hub *h, uint64_t now)
{
    unsigned char sigs[16];
    ssize_t n;
    int stop = 0;

    while ((n = read(sig_pipe[0], sigs, sizeof(sigs))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (sigs[i] == SIGUSR1) {
                heartbeat(h, now);
            } else {
                fprintf(stderr, "hub stopping on signal %d\n", sigs[i]);
                stop = 1;
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        fprintf(stderr, "hub: read signal pipe: %s\n", strerror(errno));
    return stop;
}

/* 1 if some currently open client's last valid record was from source, i.e.
 * its sensord is connected right now. Computed fresh from h->clients[]/
 * h->last_source[] rather than tracked incrementally, so every client-close
 * path (recv == 0, a hard recv error, the reject-streak close, POLLNVAL)
 * reflects it with no extra bookkeeping to keep in step.
 *
 * Assumes one sensord connection reports at most one source for its whole
 * lifetime (the IPC contract: one sensord binary per physical sensor). A
 * connection that sent both sources would make whichever one is not its
 * latest record look disconnected, dropping it to at least STALE. */
static int source_connected(const struct hub *h, int source)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (h->clients[i] >= 0 && h->last_source[i] == source)
            return 1;
    return 0;
}

/* LIVE/STALE/DEAD for one source (docs/design/01-architecture.md). Never
 * sampled is treated as DEAD: "no valid sample for 60 s" is vacuously true
 * and status.json's null value/age_s convention is the same either way. DEAD
 * (60 s with no valid sample) is checked first and overrides a disconnect,
 * since it is the stronger claim; otherwise a source still counts as STALE
 * the instant its connection closes even if its last sample is fresh, since
 * nothing is left to vouch for it continuing to be accurate. */
static enum liveness source_state_of(const struct hub *h, int source, uint64_t now)
{
    const struct source_state *s = &h->sources[source];

    if (s->last_good_ns == 0 || now - s->last_good_ns >= h->dead_ns)
        return DEAD;
    if (now - s->last_good_ns >= LIVE_PERIODS * h->sample_period_ns[source] ||
        !source_connected(h, source))
        return STALE;
    return LIVE;
}

static const char *liveness_name(enum liveness st)
{
    return st == LIVE ? "live" : st == STALE ? "stale" : "dead";
}

static const char *source_name(int source)
{
    static const char *const names[CS370_SOURCE_COUNT] = {"dht", "light"};
    return names[source];
}

/* Logs a source's LIVE/STALE/DEAD transition when status_tick notices one,
 * so degradation and recovery are an explicit log line, not just inferable
 * from a client socket closing/reopening (logged separately). The first
 * tick after startup only records a baseline; nothing has changed yet.
 * Sampled once per status_tick: a state that both starts and ends between
 * two ticks is never logged. Acceptable since status_tick runs far more
 * often than any real transition needs. */
static void log_state_change(struct hub *h, int source, uint64_t now)
{
    enum liveness st = source_state_of(h, source, now);

    if (h->state_known[source] && st != h->logged_state[source])
        fprintf(stderr, "hub %s state %s -> %s\n", source_name(source),
                liveness_name(h->logged_state[source]), liveness_name(st));
    h->logged_state[source] = st;
    h->state_known[source] = 1;
}

/* Appends one snprintf'd chunk at buf[off] and returns the new offset, or
 * (size_t)-1 on overflow (checked against cap) or if off is already
 * (size_t)-1 (a prior append in the same chain already failed). Every
 * status.json field goes through this, so append_source() and write_status()
 * below read as a plain sequence of appends instead of a repeated
 * n < 0 || (size_t)n >= cap - off check after each one. */
static size_t append_fmt(char *buf, size_t cap, size_t off, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (off == (size_t)-1)
        return (size_t)-1;
    va_start(ap, fmt);
    n = vsnprintf(buf + off, cap - off, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= cap - off)
        return (size_t)-1;
    return off + (size_t)n;
}

/* Appends one source's status.json object at buf[off] and returns the new
 * offset, or (size_t)-1 on overflow (STATUS_JSON_BUFSZ is sized so this
 * never happens; the caller treats it as "skip this write" rather than risk
 * a truncated file). value/suspect/fake are shown only once the source has
 * ever had a good sample and is not currently DEAD -- a dead or
 * never-sampled source must never look like it has a current reading
 * (CLAUDE.md). age_s stays populated as long as any good sample ever
 * arrived, DEAD or not: how long ago it was last seen remains informative
 * once the state field itself already says DEAD. */
static size_t append_source(char *buf, size_t cap, size_t off, const char *name,
                             const struct hub *h, int source, uint64_t now)
{
    const struct source_state *s = &h->sources[source];
    enum liveness st = source_state_of(h, source, now);
    int show = s->last_good_ns != 0 && st != DEAD;

    off = append_fmt(buf, cap, off,
                      "\"%s\":{\"state\":\"%s\",\"suspect\":%s,\"fake\":%s,\"age_s\":", name,
                      liveness_name(st),
                      show && (s->flags & CS370_FLAG_SUSPECT) ? "true" : "false",
                      show && (s->flags & CS370_FLAG_FAKE) ? "true" : "false");
    off = s->last_good_ns == 0
              ? append_fmt(buf, cap, off, "null")
              : append_fmt(buf, cap, off, "%.3f", (double)(now - s->last_good_ns) / 1e9);
    if (source == CS370_SOURCE_DHT)
        off = show ? append_fmt(buf, cap, off, ",\"value\":{\"temp_c\":%.1f,\"rh\":%.1f}}",
                                 s->temp_c / 10.0, s->rh / 10.0)
                   : append_fmt(buf, cap, off, ",\"value\":{\"temp_c\":null,\"rh\":null}}");
    else
        off = show ? append_fmt(buf, cap, off, ",\"value\":{\"lux\":%.3f}}", (double)s->lux)
                   : append_fmt(buf, cap, off, ",\"value\":{\"lux\":null}}");
    return off;
}

/* Atomically replaces $CS370_RUN_DIR/status.json: temp file in the same dir,
 * fsync, rename, the same idiom as the store's and profile's atomic writes.
 * A failure is logged and the previous file (if any) is left as is; the
 * dashboard's own mtime staleness check (dashboard/status.py, 10 s) is what
 * catches a status.json that stops being refreshed, so leaving a short gap
 * here on a transient error is safe rather than something to retry harder. */
static void write_status(struct hub *h, uint64_t now)
{
    char buf[STATUS_JSON_BUFSZ];
    char path[PATH_MAX], tmp_path[PATH_MAX];
    struct timespec ts;
    size_t off;
    int fd = -1, ok = 0;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        fprintf(stderr, "hub: clock_gettime(REALTIME): %s\n", strerror(errno));
        return;
    }

    off = append_fmt(buf, sizeof(buf), 0, "{\"generated_at\":%" PRIu64 ",\"sources\":{",
                      (uint64_t)ts.tv_sec);
    off = append_source(buf, sizeof(buf), off, "dht", h, CS370_SOURCE_DHT, now);
    off = append_fmt(buf, sizeof(buf), off, ",");
    off = append_source(buf, sizeof(buf), off, "light", h, CS370_SOURCE_LIGHT, now);
    off = append_fmt(buf, sizeof(buf), off, "}}\n");
    if (off == (size_t)-1) {
        fprintf(stderr, "hub: status.json buffer too small, skipping write\n");
        return;
    }

    if (snprintf(path, sizeof(path), "%s/status.json", h->run_dir) >= (int)sizeof(path) ||
        snprintf(tmp_path, sizeof(tmp_path), "%s/.status.json.tmp", h->run_dir) >=
            (int)sizeof(tmp_path)) {
        fprintf(stderr, "hub: status.json path too long\n");
        return;
    }

    fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        fprintf(stderr, "hub: open %s: %s\n", tmp_path, strerror(errno));
        goto out;
    }
    if (write(fd, buf, off) != (ssize_t)off) {
        fprintf(stderr, "hub: write %s: %s\n", tmp_path, strerror(errno));
        goto out;
    }
    if (fsync(fd) != 0) {
        fprintf(stderr, "hub: fsync %s: %s\n", tmp_path, strerror(errno));
        goto out;
    }
    close_fd(&fd, "status.json.tmp");
    if (rename(tmp_path, path) != 0) {
        fprintf(stderr, "hub: rename %s to %s: %s\n", tmp_path, path, strerror(errno));
        goto out;
    }
    ok = 1;

out:
    close_fd(&fd, "status.json.tmp");
    if (!ok && unlink(tmp_path) != 0 && errno != ENOENT)
        fprintf(stderr, "hub: unlink %s: %s\n", tmp_path, strerror(errno));
}

/* Writes status.json and reschedules the next write, unconditionally: even a
 * failed write (logged by write_status) must not stall the cadence. */
static void status_tick(struct hub *h, uint64_t now)
{
    log_state_change(h, CS370_SOURCE_DHT, now);
    log_state_change(h, CS370_SOURCE_LIGHT, now);
    write_status(h, now);
    h->next_status_ns = now + h->status_write_ns;
}

/* ------------------------------------------------------------------------
 * 5. Store link: connect, retry with backoff, forward the queue
 * ---------------------------------------------------------------------- */

/* Arms the retry timer from the backoff. Returns the delay chosen, in ms. */
static uint32_t schedule_connect(struct hub *h, uint64_t now)
{
    uint32_t d = cs370_backoff_next(&h->backoff);

    h->next_connect_ns = now + d * NS_PER_MS;
    return d;
}

/*
 * The store connection is gone (closed, send/recv error). Closes it and
 * schedules the next connect attempt.
 *
 * Backoff policy: the retry delay doubles on every loss (500 ms, 1 s, 2 s,
 * 4 s, capped at 8 s, see ipc.h) and is reset to 500 ms ONLY HERE, and only if
 * this connection stayed up for at least STORE_HEALTHY_NS. Neither a
 * successful connect() nor a successful send() resets it: a store in a crash
 * loop accepts the connection and swallows a record into the socket buffer
 * before dying, so both look healthy for an instant. Resetting on them made
 * the hub reconnect every 500 ms and flood the log with "store lost" /
 * "store connected" lines (issue #39). Time-up is the only evidence that
 * the store is actually working.
 *
 * Records still in the queue stay there (bounded at 256, oldest dropped) and
 * are resent in order after the next successful connect.
 *
 * Example: store dies 100 ms after each connect -> retries at 0.5, 1, 2, 4,
 * 8, 8, 8 s ... Store ran 5 minutes then died -> next retry in 0.5 s.
 */
static void store_lost(struct hub *h, const char *why, uint64_t now)
{
    close_fd(&h->store_fd, "store");
    if (now - h->store_connected_ns >= STORE_HEALTHY_NS)
        cs370_backoff_reset(&h->backoff);
    uint32_t d = schedule_connect(h, now);
    fprintf(stderr, "hub store lost: %s, queued=%zu, retry in %" PRIu32 " ms\n",
            why, h->q.len, d);
}

/* Sends queued records until the queue is empty or the socket is full. A
 * record leaves the queue only after its send succeeded.
 *
 * Delivery does not touch the backoff: a send that succeeds only proves the
 * record reached the kernel socket buffer, not that the store processed it.
 * See store_lost() for when the backoff is reset.
 *
 * Error handling: EINTR retries the same record; EAGAIN/EWOULDBLOCK means the
 * store's socket is full, so it stops and leaves the record queued (the
 * pollset then asks for POLLOUT); anything else treats the store as lost.
 * cs370_send_record has already logged unexpected errors. */
static void flush(struct hub *h, uint64_t now)
{
    const struct cs370_record *r;

    while (h->store_fd >= 0 && (r = hub_queue_peek(&h->q)) != NULL) {
        if (cs370_send_record(h->store_fd, r) == 0) {
            hub_queue_pop(&h->q);
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return; /* poll for POLLOUT */
        store_lost(h, strerror(errno), now);
    }
}

/* One connect attempt to store.sock. On failure it arms the backoff timer
 * (an absent or refusing store is routine and logged as "unavailable"; other
 * errors were already logged by cs370_connect). On success it makes the fd
 * non-blocking (closing it and retrying later if that fails), remembers when
 * it connected for store_lost()'s health check, reports any pending drop
 * total, and flushes whatever queued up while the store was away. */
static void store_try_connect(struct hub *h, uint64_t now)
{
    int fd = cs370_connect(h->store_path);

    if (fd < 0) {
        int e = errno;
        uint32_t d = schedule_connect(h, now);
        /* cs370_connect already logged any other errno. */
        if (e == ENOENT || e == ECONNREFUSED || e == EAGAIN || e == EINTR)
            fprintf(stderr, "hub store unavailable: %s, retry in %" PRIu32 " ms\n",
                    strerror(e), d);
        return;
    }
    if (set_nonblock(fd) != 0) {
        close_fd(&fd, "store");
        schedule_connect(h, now);
        return;
    }
    h->store_fd = fd;
    h->store_connected_ns = now;
    fprintf(stderr, "hub store connected, queued=%zu\n", h->q.len);
    log_drops(h, now, 1);
    flush(h, now);
}

/* Handles poll events on the store connection (called only while it is up).
 * The store never sends anything, so readable means it closed or errored:
 *   recv == 0            -> store closed: store_lost("closed")
 *   hard recv error      -> store_lost(strerror)
 *   a real or oversized
 *   message (n == 1 or
 *   EMSGSIZE)            -> unexpected data, logged and ignored
 *   EAGAIN/EINTR         -> nothing to do
 * POLLOUT means the store's socket has room again, so queued records resume.
 * POLLNVAL means store_fd is not an open fd at all. poll() would report it
 * again on every round and nothing else would clear it, so the hub would spin
 * (issue #42). The fd is forgotten without close(), since there is nothing
 * open to close, and the loss goes through store_lost() like any other. */
static void handle_store(struct hub *h, short revents, uint64_t now)
{
    if (revents & POLLNVAL) {
        h->store_fd = -1;
        store_lost(h, "invalid fd (POLLNVAL)", now);
        return;
    }
    if (revents & (POLLIN | POLLHUP | POLLERR)) {
        struct cs370_record junk;
        int n = cs370_recv_record(h->store_fd, &junk);

        if (n == 0) {
            store_lost(h, "closed", now);
            return;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR &&
            errno != EMSGSIZE) {
            store_lost(h, strerror(errno), now);
            return;
        }
        if (n == 1 || (n < 0 && errno == EMSGSIZE))
            fprintf(stderr, "hub store sent unexpected data, ignored\n");
    }
    if (h->store_fd >= 0 && (revents & POLLOUT))
        flush(h, now);
}

/* ------------------------------------------------------------------------
 * 6. Clients: accept, receive, validate, enqueue
 * ---------------------------------------------------------------------- */

/* Why cs370_record_valid() rejected r, for the log line. Only called for a
 * record cs370_record_valid() rejected; the checks run most-specific first,
 * and "invalid" covers every other validity rule. */
static const char *reject_reason(const struct cs370_record *r)
{
    if (r->crc32 != crc32_of(r, offsetof(struct cs370_record, crc32)))
        return "crc";
    if (r->source >= CS370_SOURCE_COUNT)
        return "source";
    return "invalid";
}

/* " sensor=dht" or " sensor=light" for a client whose last valid record came
 * from that source, else "". Client log lines print the fd as fd=, which is
 * reused after a sensord restart; the sensor tag says which sensor it is
 * (issue #44). It comes from the last VALID record, because the source byte
 * of a record that failed its CRC cannot be trusted. */
static const char *sensor_tag(const struct hub *h, int slot)
{
    switch (h->last_source[slot]) {
    case CS370_SOURCE_DHT:
        return " sensor=dht";
    case CS370_SOURCE_LIGHT:
        return " sensor=light";
    default:
        return "";
    }
}

/* Counts one invalid message from the client in h->clients[slot] and logs
 * "hub reject ... reason=<why>", at most REJECT_LOG_BURST lines per
 * REJECT_LOG_NS (the rest are counted for end_reject_window's summary), so a
 * broken sensord cannot bury real events in the log. The client stays
 * connected unless this is its REJECT_CLOSE_AFTER-th invalid message in a
 * row; then it is closed with a log line (issue #41). claimed_source is the
 * record's source byte when its CRC passed (so the byte is what the client
 * really sent), else -1; it is logged as source=. */
static void client_reject(struct hub *h, int slot, const char *why, int claimed_source,
                          uint64_t now)
{
    int fd = h->clients[slot];
    char claimed[24] = "";

    if (claimed_source >= 0)
        snprintf(claimed, sizeof(claimed), " source=%d", claimed_source);

    h->rejected++;
    end_reject_window(h, now);
    if (h->reject_lines == 0)
        h->reject_window_ns = now;
    if (h->reject_lines < REJECT_LOG_BURST) {
        h->reject_lines++;
        fprintf(stderr, "hub reject fd=%d%s reason=%s%s\n", fd, sensor_tag(h, slot), why,
                claimed);
    } else {
        h->reject_suppressed++;
    }
    if (++h->bad_streak[slot] >= REJECT_CLOSE_AFTER) {
        fprintf(stderr, "hub client fd=%d%s closing after %d consecutive rejects\n", fd,
                sensor_tag(h, slot), REJECT_CLOSE_AFTER);
        close_fd(&h->clients[slot], "client");
        h->accept_resume_ns = 0; /* an fd is free: a paused accept may retry */
    }
}

/* Reads one message from the client in h->clients[slot] (poll said it is
 * readable) and handles the outcome:
 *   a valid record   -> queued, then flushed to the store if it is up; a
 *                       queue overflow (oldest dropped) is logged via log_drops.
 *                       Resets the client's run of rejects.
 *   an invalid one   -> client_reject() with its reason (crc, source,
 *                       invalid): counted, logged (rate-limited), and the
 *                       client is closed after REJECT_CLOSE_AFTER in a row
 *   wrong size       -> the same, as reason=size (EMSGSIZE)
 *   recv == 0        -> the client closed; its slot is freed
 *   EINTR, EAGAIN,
 *   EWOULDBLOCK      -> nothing to read after all; ignored. The client fd is
 *                       non-blocking (see handle_accept), so a readiness
 *                       report that recv() cannot satisfy lands here instead
 *                       of blocking the whole hub.
 *   any other error  -> logged and the client is closed. */
static void handle_client(struct hub *h, int slot, uint64_t now)
{
    struct cs370_record r;
    int fd = h->clients[slot];
    int n = cs370_recv_record(fd, &r);

    if (n == 1) {
        if (!cs370_record_valid(&r)) {
            const char *why = reject_reason(&r);
            client_reject(h, slot, why, strcmp(why, "crc") ? r.source : -1, now);
            return;
        }
        h->bad_streak[slot] = 0;
        h->last_source[slot] = r.source;
        if (!(r.flags & CS370_FLAG_MISSING)) {
            struct source_state *src = &h->sources[r.source];

            src->last_good_ns = now;
            src->flags = r.flags;
            if (r.source == CS370_SOURCE_DHT) {
                src->temp_c = r.temp_c;
                src->rh = r.rh;
            } else {
                src->lux = r.lux;
            }
        }
        if (hub_queue_push(&h->q, &r))
            log_drops(h, now, 0);
        flush(h, now);
        return;
    }
    if (n == 0) {
        fprintf(stderr, "hub client fd=%d%s closed\n", fd, sensor_tag(h, slot));
        close_fd(&h->clients[slot], "client");
        h->accept_resume_ns = 0; /* an fd is free: a paused accept may retry */
        return;
    }
    if (errno == EMSGSIZE) {
        client_reject(h, slot, "size", -1, now);
        return;
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        return;
    fprintf(stderr, "hub client fd=%d%s recv: %s, closing\n", fd, sensor_tag(h, slot),
            strerror(errno));
    close_fd(&h->clients[slot], "client");
    h->accept_resume_ns = 0; /* an fd is free: a paused accept may retry */
}

/* Accepts one pending connection on the listener and gives it a free slot.
 *   EMFILE, ENFILE,
 *   ENOBUFS, ENOMEM  -> out of fds or memory. The connection stays in the
 *                       backlog and the listener stays POLLIN-ready, so
 *                       polling it again would spin the loop (issue #43).
 *                       Instead it is left out of the pollset for
 *                       ACCEPT_PAUSE_NS, or until a client closes and frees
 *                       an fd. "paused" and "resumed" are logged once each
 *                       per episode (cs370_accept still logs each failed try,
 *                       so at most one line per pause).
 *   other failure    -> nothing to do (cs370_accept logged it unless it was
 *                       EAGAIN/EINTR)
 *   no free slot     -> the connection is refused (closed) with a log line;
 *                       the first MAX_CLIENTS keep working
 *   O_NONBLOCK fails -> the connection is closed and the failure was logged
 *                       by set_nonblock(); the hub keeps running
 * The accepted fd must be made non-blocking here: accept4() does not copy
 * O_NONBLOCK from the listener, and a blocking client fd would let one
 * spurious POLLIN freeze the whole single-threaded loop (issue #40). */
static void handle_accept(struct hub *h, uint64_t now)
{
    int fd = cs370_accept(h->lfd);

    if (fd < 0) {
        int e = errno;
        if (e == EMFILE || e == ENFILE || e == ENOBUFS || e == ENOMEM) {
            if (!h->accept_paused)
                fprintf(stderr, "hub accept paused: %s, retry in %llu ms\n", strerror(e),
                        (unsigned long long)(ACCEPT_PAUSE_NS / NS_PER_MS));
            h->accept_paused = 1;
            h->accept_resume_ns = now + ACCEPT_PAUSE_NS;
        }
        return; /* logged by cs370_accept unless EAGAIN/EINTR */
    }
    if (h->accept_paused) {
        fprintf(stderr, "hub accept resumed\n");
        h->accept_paused = 0;
    }
    /* Issue #98: a client slot only for a process of this user. Logged by
     * the check. */
    if (cs370_peer_check(fd, geteuid()) != 0) {
        close_fd(&fd, "client");
        return;
    }
    if (set_nonblock(fd) != 0) {
        close_fd(&fd, "client");
        return;
    }
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (h->clients[i] < 0) {
            h->clients[i] = fd;
            h->bad_streak[i] = 0;
            h->last_source[i] = -1;
            fprintf(stderr, "hub client fd=%d connected\n", fd);
            return;
        }
    }
    fprintf(stderr, "hub client limit %d reached, refusing fd=%d\n", MAX_CLIENTS, fd);
    close_fd(&fd, "client");
}

/* ------------------------------------------------------------------------
 * 7. Poll loop
 * ---------------------------------------------------------------------- */

/* Fills ps for the next poll(): signal pipe and listener (always, POLLIN;
 * the listener's fd is -1, which poll() skips, while accept is paused),
 * the store if connected (POLLIN to notice it closing, plus POLLOUT only
 * while records are queued, so an idle writable socket does not spin the
 * loop), then each connected client (POLLIN). Records which pfd index is the
 * store and which h->clients[] slot each client pfd belongs to. */
static void build_pollset(const struct hub *h, struct pollset *ps)
{
    int n = SLOT_FIRST_DYNAMIC;

    ps->pfd[SLOT_SIG] = (struct pollfd){.fd = sig_pipe[0], .events = POLLIN};
    ps->pfd[SLOT_LISTEN] = (struct pollfd){
        .fd = h->accept_resume_ns ? -1 : h->lfd,
        .events = POLLIN,
    };
    ps->store_idx = -1;
    if (h->store_fd >= 0) {
        ps->store_idx = n;
        ps->pfd[n++] = (struct pollfd){
            .fd = h->store_fd,
            .events = (short)(POLLIN | (h->q.len ? POLLOUT : 0)),
        };
    }
    ps->first_client = n;
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (h->clients[i] >= 0) {
            ps->slot_at[n] = i;
            ps->pfd[n++] = (struct pollfd){.fd = h->clients[i], .events = POLLIN};
        }
    }
    ps->nfds = n;
}

/* How long poll() may sleep, in ms (rounded up so a timer is never early):
 * until the next heartbeat, the next store connect attempt if the store is
 * down, the end of an accept pause, the end of a reject log window with
 * lines held back, or the end of the drop-log interval while a drop total is
 * unlogged, whichever comes first. 0 if a timer is already due. */
static int poll_timeout_ms(const struct hub *h, uint64_t now)
{
    uint64_t next = h->next_heartbeat_ns;

    if (h->next_status_ns < next)
        next = h->next_status_ns;
    if (h->store_fd < 0 && h->next_connect_ns < next)
        next = h->next_connect_ns;
    if (h->accept_resume_ns && h->accept_resume_ns < next)
        next = h->accept_resume_ns;
    if (h->reject_suppressed && h->reject_window_ns + REJECT_LOG_NS < next)
        next = h->reject_window_ns + REJECT_LOG_NS;
    if (h->q.dropped != h->logged_dropped && h->last_drop_log_ns + DROP_LOG_NS < next)
        next = h->last_drop_log_ns + DROP_LOG_NS;
    if (next <= now)
        return 0;
    uint64_t ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* Opens the listener, then serves until a stop signal or a poll failure.
 * Each round: poll, then in order signals (stop breaks out), store events,
 * client data, new connections, the store reconnect timer, the heartbeat
 * timer. Returns 0 after a stop signal (having made a best-effort flush and
 * logged anything undelivered), 1 on a listener or poll() failure. A poll()
 * interrupted by a signal (EINTR) simply starts the round again.
 *
 * POLLNVAL (the fd is not open) would repeat on every round and spin the loop
 * (issue #42): on the signal pipe or the listener it is fatal (exit 1, the
 * supervisor restarts us); on a client the slot is forgotten without close();
 * on the store see handle_store(). */
static int hub_run(struct hub *h)
{
    struct pollset ps;
    uint64_t now;

    h->lfd = cs370_listen(h->hub_path);
    if (h->lfd < 0 || set_nonblock(h->lfd) != 0)
        return 1;

    fprintf(stderr, "hub start listen=%s store=%s\n", h->hub_path, h->store_path);
    now = now_ns();
    heartbeat(h, now);
    status_tick(h, now);
    store_try_connect(h, now);

    for (;;) {
        build_pollset(h, &ps);
        int rc = poll(ps.pfd, (nfds_t)ps.nfds, poll_timeout_ms(h, now_ns()));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "hub: poll: %s\n", strerror(errno));
            return 1;
        }
        now = now_ns();

        if ((ps.pfd[SLOT_SIG].revents | ps.pfd[SLOT_LISTEN].revents) & POLLNVAL) {
            fprintf(stderr, "hub: %s fd invalid (POLLNVAL), exiting\n",
                    (ps.pfd[SLOT_SIG].revents & POLLNVAL) ? "signal pipe" : "listener");
            return 1;
        }
        if ((ps.pfd[SLOT_SIG].revents & POLLIN) && handle_signals(h, now))
            break;
        if (ps.store_idx >= 0 && ps.pfd[ps.store_idx].revents)
            handle_store(h, ps.pfd[ps.store_idx].revents, now);
        for (int k = ps.first_client; k < ps.nfds; k++) {
            if (ps.pfd[k].revents & POLLNVAL) {
                fprintf(stderr, "hub client fd=%d%s invalid (POLLNVAL), dropping\n",
                        ps.pfd[k].fd, sensor_tag(h, ps.slot_at[k]));
                h->clients[ps.slot_at[k]] = -1; /* not open: nothing to close */
                h->accept_resume_ns = 0;
            } else if (ps.pfd[k].revents) {
                handle_client(h, ps.slot_at[k], now);
            }
        }
        if (ps.pfd[SLOT_LISTEN].revents & POLLIN)
            handle_accept(h, now);
        if (h->accept_resume_ns && now >= h->accept_resume_ns)
            h->accept_resume_ns = 0; /* poll the listener again */
        end_reject_window(h, now);
        log_drops_due(h, now);
        if (h->store_fd < 0 && now >= h->next_connect_ns)
            store_try_connect(h, now);
        if (now >= h->next_heartbeat_ns)
            heartbeat(h, now);
        if (now >= h->next_status_ns)
            status_tick(h, now);
    }

    flush(h, now_ns()); /* best effort; the store may be slow or gone */
    if (h->q.len)
        fprintf(stderr, "hub exit with queued=%zu undelivered\n", h->q.len);
    return 0;
}

/* ------------------------------------------------------------------------
 * 8. Lifecycle
 * ---------------------------------------------------------------------- */

/* Puts h in its start state (every fd -1, empty queue, backoff at its
 * minimum) and resolves the hub.sock, store.sock and status.json paths from
 * the run dir. Returns 0, or -1 if the run dir is unusable (cs370_run_dir
 * logs why, e.g. a mode other than 0700). Opens no fds, so shutdown is safe
 * after a failure. */
static int hub_init(struct hub *h)
{
    h->lfd = -1;
    h->store_fd = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        h->clients[i] = -1;
    hub_queue_init(&h->q);
    cs370_backoff_reset(&h->backoff);

    if (cs370_run_dir(h->run_dir, sizeof(h->run_dir)) != 0 ||
        cs370_sock_path(h->hub_path, sizeof(h->hub_path), h->run_dir, CS370_HUB_SOCK) != 0 ||
        cs370_sock_path(h->store_path, sizeof(h->store_path), h->run_dir, CS370_STORE_SOCK) != 0)
        return -1;

    h->status_write_ns = STATUS_WRITE_NS;
    h->dead_ns = DEAD_NS_DEFAULT;
    h->sample_period_ns[CS370_SOURCE_DHT] = DHT_SAMPLE_PERIOD_NS_DEFAULT;
    h->sample_period_ns[CS370_SOURCE_LIGHT] = LIGHT_SAMPLE_PERIOD_NS_DEFAULT;
    env_override_u64("CS370_HUB_STATUS_WRITE_NS", UINT64_MAX / 4, &h->status_write_ns);
    env_override_u64("CS370_HUB_DEAD_NS", UINT64_MAX / 4, &h->dead_ns);
    env_override_u64("CS370_HUB_DHT_PERIOD_NS", UINT64_MAX / 4,
                      &h->sample_period_ns[CS370_SOURCE_DHT]);
    env_override_u64("CS370_HUB_LIGHT_PERIOD_NS", UINT64_MAX / 4,
                      &h->sample_period_ns[CS370_SOURCE_LIGHT]);
    return 0;
}

/* Creates the (close-on-exec, non-blocking) self-pipe and routes SIGTERM,
 * SIGINT and SIGUSR1 to on_signal(). Returns 0, or -1 after logging the
 * failing call. */
static int install_signals(void)
{
    struct sigaction sa;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "hub: pipe2: %s\n", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "hub: sigaction: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Releases everything, in this order: clients, store connection, listener
 * (and unlinks hub.sock, so a restart does not find a stale socket), signal
 * pipe. Safe on a partly started hub because unset fds are -1. Logs the exit
 * status last so a supervisor can see how the hub ended. */
static void hub_shutdown(struct hub *h, int status)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        close_fd(&h->clients[i], "client");
    close_fd(&h->store_fd, "store");
    if (h->lfd >= 0) {
        close_fd(&h->lfd, "listener");
        if (unlink(h->hub_path) != 0 && errno != ENOENT)
            fprintf(stderr, "hub: unlink %s: %s\n", h->hub_path, strerror(errno));
    }
    close_fd(&sig_pipe[0], "signal pipe");
    close_fd(&sig_pipe[1], "signal pipe");
    fprintf(stderr, "hub exit status=%d\n", status);
}

/* init -> signals -> serve -> shutdown; cleanup runs on every path. */
int main(void)
{
    struct hub *h = &hub;
    int status = 1;

    if (hub_init(h) != 0 || install_signals() != 0)
        goto out;
    status = hub_run(h);

out:
    hub_shutdown(h, status);
    return status;
}
