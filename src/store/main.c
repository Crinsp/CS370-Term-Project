/*
 * store: accepts the hub's connection on $CS370_RUN_DIR/store.sock, validates
 * every record and appends the valid ones to the current segment in
 * $CS370_DATA_DIR (docs/DESIGN.md section 4). On start it also repairs the
 * previous boot's segment if a power cut tore it (seglog_recover()),
 * rotates to a new segment once the current one reaches
 * CS370_SEGLOG_MAX_BYTES (seglog_rotate()), and deletes segments older
 * than CS370_RETENTION_DAYS at startup and after each rotation
 * (seglog_retain()).
 *
 * Data flow:
 *   hub --store.sock--> validate --> seglog (write, fdatasync batch) --> segment
 * Invalid records (bad CRC, unknown source, wrong size, any other
 * cs370_record_valid() failure) are counted and logged and never written.
 * Durability is seglog's job: fdatasync every 13 records or 5 s.
 *
 * Disk full: once a write or fdatasync fails (ENOSPC, or any other error),
 * seglog stops appending for good. The store keeps running, keeps draining
 * the hub so the hub does not back up, and counts what it could not store;
 * the heartbeat carries state=enospc|failed for the dashboard to pick up.
 *
 * Structure: one thread, one poll() loop over the signal self-pipe, the
 * listener and (when connected) the hub. The store serves exactly one hub; a
 * new connection replaces the old one (after draining what the old one sent),
 * which covers a hub that restarted before its EOF was noticed. All sockets
 * are non-blocking.
 *
 * Signals: SIGTERM/SIGINT stop it (drain the hub, final fdatasync, close
 * everything); SIGUSR1 prints a heartbeat line now.
 * Exit codes: 0 after SIGTERM/SIGINT, 1 on a startup, poll, clock or final
 * sync failure.
 */
#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "record.h"
#include "rss.h"
#include "seglog.h"

/* ------------------------------------------------------------------------
 * 1. Constants and types
 * ---------------------------------------------------------------------- */

#define NS_PER_MS    1000000ull
#define HEARTBEAT_NS (30ull * 1000000000ull) /* CLAUDE.md: heartbeat within 60 s */
#define RECV_BATCH   64 /* records per poll round, so signals and timers keep up */
#define DATA_SUBDIR  ".local/share/cs370/data" /* under $HOME when CS370_DATA_DIR is unset */

enum { SLOT_SIG, SLOT_LISTEN, SLOT_HUB, POLL_MAX };

/* All store state. Every fd field is -1 when unset, so cleanup can close
 * whatever exists without tracking how far startup got. */
struct store {
    int lfd;                    /* listener on store.sock (non-blocking) */
    int hub_fd;                 /* the hub's connection (non-blocking), or -1 */
    struct seglog log;
    uint64_t boot_id;
    uint64_t next_heartbeat_ns;
    uint64_t rejected;          /* invalid records since start */
    uint64_t unstored;          /* valid records the log refused (disk full/error) */
    off_t max_segment_bytes;    /* rotate once the segment reaches this; CS370_SEGLOG_MAX_BYTES */
    uint64_t retention_s;       /* delete segments older than this; CS370_RETENTION_DAYS */
    char sock_path[PATH_MAX];
    char data_dir[PATH_MAX];
    char seg_name[64];
};

static struct store store;
static int sig_pipe[2] = {-1, -1};

/* ------------------------------------------------------------------------
 * 2. Small utilities
 * ---------------------------------------------------------------------- */

/* As in the hub: CLOCK_MONOTONIC failing means something is badly wrong and
 * every timer depends on it, so exit. The kernel closes our fds (seglog has
 * at most 5 s of unsynced records), and the next start's cs370_listen()
 * removes the stale store.sock. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "store: clock_gettime: %s, exiting\n", strerror(errno));
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Wall-clock seconds for the segment header; advisory, so a failure is
 * logged and recorded as 0. */
static uint64_t wall_s(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        fprintf(stderr, "store: clock_gettime realtime: %s\n", strerror(errno));
        return 0;
    }
    return (uint64_t)ts.tv_sec;
}

static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "store: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        fprintf(stderr, "store: fcntl O_NONBLOCK: %s\n", strerror(errno));
        return -1;
    }
    return 0;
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
            fprintf(stderr, "store: mkdir %s: %s\n", path, strerror(e));
            errno = e;
            return -1;
        }
        if (c == '\0')
            break;
    }
    if (stat(path, &st) != 0) {
        fprintf(stderr, "store: stat %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode)) {
        errno = ENOTDIR;
        fprintf(stderr, "store: data dir %s is not a directory\n", path);
        return -1;
    }
    return 0;
}

/* $CS370_DATA_DIR, or $HOME/.local/share/cs370/data; created if missing. */
static int data_dir(char *buf, size_t len)
{
    const char *env = getenv("CS370_DATA_DIR");
    int n;

    if (env && *env) {
        n = snprintf(buf, len, "%s", env);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            errno = ENOENT;
            fprintf(stderr, "store: data dir: neither CS370_DATA_DIR nor HOME is set\n");
            return -1;
        }
        n = snprintf(buf, len, "%s/%s", home, DATA_SUBDIR);
    }
    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        fprintf(stderr, "store: data dir: %s\n", strerror(errno));
        return -1;
    }
    return make_dirs(buf);
}

/* Parses env as a decimal in [1, max] into *out. Unset, empty, zero,
 * malformed or over max: logs a warning and leaves *out at the default,
 * same as a bad CS370_DATA_DIR override just failing later -- here max
 * guards the arithmetic (an off_t cast, a days-to-seconds multiply) this
 * value feeds, instead of a path. */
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
        fprintf(stderr, "store: %s=%s is not a number from 1 to %" PRIu64 ", using the default\n",
                env_name, env, max);
        return;
    }
    *out = v;
}

/* Rotate once the segment reaches this many bytes; CS370_SEGLOG_MAX_BYTES
 * overrides the DESIGN.md default (8 MiB) so tests don't write that much.
 * Capped at INT64_MAX: off_t is signed, and a larger value would wrap
 * negative, making seglog_should_rotate() true for every size. */
static off_t segment_max_bytes(void)
{
    uint64_t v = SEGLOG_MAX_BYTES_DEFAULT;

    env_override_u64("CS370_SEGLOG_MAX_BYTES", (uint64_t)INT64_MAX, &v);
    return (off_t)v;
}

#define SECONDS_PER_DAY (24ull * 3600ull)

/* Delete segments older than this many days; CS370_RETENTION_DAYS
 * overrides the DESIGN.md default (14) so tests don't wait that long.
 * Capped so days * SECONDS_PER_DAY cannot wrap uint64_t: a wrapped value
 * could come out tiny, turning "keep 14 days" into "delete everything
 * immediately". */
static uint64_t retention_seconds(void)
{
    uint64_t days = RETENTION_DAYS_DEFAULT;

    env_override_u64("CS370_RETENTION_DAYS", UINT64_MAX / SECONDS_PER_DAY, &days);
    return days * SECONDS_PER_DAY;
}

/* Deletes segments older than s->retention_s, never the one currently
 * being written to. Best effort: logs its own failures and never blocks
 * startup or a rotation over them. */
static void store_retain(struct store *s)
{
    seglog_retain(s->data_dir, wall_s(), s->retention_s, s->seg_name[0] ? s->seg_name : NULL);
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

/* The liveness line the supervisor and the tests read. state is ok, enospc
 * or failed; the dashboard flag comes from here until status is exported. */
static void heartbeat(struct store *s, uint64_t now)
{
    fprintf(stderr,
            "store alive hub=%s appended=%" PRIu64 " rejected=%" PRIu64
            " unstored=%" PRIu64 " unsynced=%u state=%s segment=%s rss_kb=%ld\n",
            s->hub_fd >= 0 ? "up" : "down", s->log.appended, s->rejected, s->unstored,
            s->log.unsynced, seglog_state_name(s->log.state),
            s->seg_name[0] ? s->seg_name : "none", cs370_rss_kb());
    s->next_heartbeat_ns = now + HEARTBEAT_NS;
}

/* Drains the signal pipe. Returns 1 if a stop signal arrived. */
static int handle_signals(struct store *s, uint64_t now)
{
    unsigned char sigs[16];
    ssize_t n;
    int stop = 0;

    while ((n = read(sig_pipe[0], sigs, sizeof(sigs))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (sigs[i] == SIGUSR1) {
                heartbeat(s, now);
            } else {
                fprintf(stderr, "store stopping on signal %d\n", sigs[i]);
                stop = 1;
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        fprintf(stderr, "store: read signal pipe: %s\n", strerror(errno));
    return stop;
}

/* ------------------------------------------------------------------------
 * 4. Hub connection: receive, validate, append
 * ---------------------------------------------------------------------- */

/* Same reasons the hub logs; only called for a record that failed
 * cs370_record_valid(). */
static const char *reject_reason(const struct cs370_record *r)
{
    if (r->crc32 != crc32_of(r, offsetof(struct cs370_record, crc32)))
        return "crc";
    if (r->source >= CS370_SOURCE_COUNT)
        return "source";
    return "invalid";
}

/* Rotates to a new segment once the current one reaches
 * s->max_segment_bytes, then sweeps for segments past retention (a new
 * segment existing is as good a checkpoint as a fresh boot to do that).
 * wall_s() is only read when actually rotating, not on every append.
 * Best effort: a rotation failure (e.g. ENOSPC creating the new segment)
 * stops the log the same way any other seglog failure does; seglog_rotate()
 * logs it. */
static void store_maybe_rotate(struct store *s)
{
    if (!seglog_should_rotate(&s->log, s->max_segment_bytes))
        return;
    if (seglog_rotate(&s->log, s->data_dir, wall_s(), s->seg_name, sizeof(s->seg_name)) != 0) {
        s->seg_name[0] = '\0';
        return;
    }
    store_retain(s);
}

/* Reads up to max messages from the hub, stopping early when the socket is
 * empty or the hub is gone:
 *   valid record  -> appended; if the log has stopped it is counted unstored
 *                    (seglog logged the ENOSPC/error once), otherwise rotated
 *                    if that pushed the segment past its size limit
 *   invalid       -> counted and logged with its reason, never written
 *   wrong size    -> counted and logged as reason=size (EMSGSIZE)
 *   recv == 0     -> the hub closed; its fd is closed
 *   EAGAIN, EINTR -> nothing (more) to read
 *   other error   -> logged and the hub fd is closed */
static void handle_hub(struct store *s, int max, uint64_t now)
{
    struct cs370_record r;

    for (int i = 0; i < max && s->hub_fd >= 0; i++) {
        int n = cs370_recv_record(s->hub_fd, &r);

        if (n == 1) {
            if (!cs370_record_valid(&r)) {
                s->rejected++;
                fprintf(stderr, "store reject seq=%" PRIu32 " src=%u reason=%s\n", r.seq,
                        (unsigned)r.source, reject_reason(&r));
            } else if (seglog_append(&s->log, &r, now) != 0) {
                s->unstored++;
            } else {
                store_maybe_rotate(s);
            }
            continue;
        }
        if (n == 0) {
            fprintf(stderr, "store hub closed\n");
            close_fd(&s->hub_fd, "hub");
            return;
        }
        if (errno == EMSGSIZE) {
            s->rejected++;
            fprintf(stderr, "store reject reason=size\n");
            continue;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return;
        fprintf(stderr, "store hub recv: %s, closing\n", strerror(errno));
        close_fd(&s->hub_fd, "hub");
        return;
    }
}

/* Accepts a pending connection. If a hub is already connected, whatever it
 * sent is drained and appended first, then it is replaced. */
static void handle_accept(struct store *s, uint64_t now)
{
    int fd = cs370_accept(s->lfd);

    if (fd < 0)
        return; /* logged by cs370_accept unless EAGAIN/EINTR */
    /* Before the current hub can be replaced (issue #98): only a process of
     * this user may take over the hub's connection. Logged by the check. */
    if (cs370_peer_check(fd, geteuid()) != 0) {
        close_fd(&fd, "hub");
        return;
    }
    if (set_nonblock(fd) != 0) {
        close_fd(&fd, "hub");
        return;
    }
    if (s->hub_fd >= 0) {
        handle_hub(s, INT_MAX, now);
        if (s->hub_fd >= 0)
            fprintf(stderr, "store hub replaced by a new connection\n");
        close_fd(&s->hub_fd, "hub");
    }
    s->hub_fd = fd;
    fprintf(stderr, "store hub connected\n");
}

/* ------------------------------------------------------------------------
 * 5. Poll loop
 * ---------------------------------------------------------------------- */

static int poll_timeout_ms(const struct store *s, uint64_t now)
{
    uint64_t next = s->next_heartbeat_ns;
    uint64_t sync = seglog_sync_deadline(&s->log);

    if (sync < next)
        next = sync;
    if (next <= now)
        return 0;
    uint64_t ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* Serves until a stop signal (returns 0, after draining the hub) or a poll
 * failure (returns 1). The final fdatasync happens in store_shutdown(). */
static int store_run(struct store *s)
{
    struct pollfd pfd[POLL_MAX];
    uint64_t now;

    s->lfd = cs370_listen(s->sock_path);
    if (s->lfd < 0 || set_nonblock(s->lfd) != 0)
        return 1;

    fprintf(stderr, "store start listen=%s data=%s boot_id=%" PRIu64 "\n", s->sock_path,
            s->data_dir, s->boot_id);
    now = now_ns();
    heartbeat(s, now);

    for (;;) {
        nfds_t nfds = s->hub_fd >= 0 ? SLOT_HUB + 1 : SLOT_HUB;

        pfd[SLOT_SIG] = (struct pollfd){.fd = sig_pipe[0], .events = POLLIN};
        pfd[SLOT_LISTEN] = (struct pollfd){.fd = s->lfd, .events = POLLIN};
        pfd[SLOT_HUB] = (struct pollfd){.fd = s->hub_fd, .events = POLLIN};
        int rc = poll(pfd, nfds, poll_timeout_ms(s, now_ns()));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "store: poll: %s\n", strerror(errno));
            return 1;
        }
        now = now_ns();

        if ((pfd[SLOT_SIG].revents & POLLIN) && handle_signals(s, now))
            break;
        if (nfds > SLOT_HUB && pfd[SLOT_HUB].revents)
            handle_hub(s, RECV_BATCH, now);
        if (pfd[SLOT_LISTEN].revents & POLLIN)
            handle_accept(s, now);
        if (seglog_sync_due(&s->log, now))
            seglog_sync(&s->log); /* a failure stops the log; seglog logged it */
        if (now >= s->next_heartbeat_ns)
            heartbeat(s, now);
    }

    handle_hub(s, INT_MAX, now_ns()); /* append what the hub already sent */
    return 0;
}

/* ------------------------------------------------------------------------
 * 6. Lifecycle
 * ---------------------------------------------------------------------- */

/* Puts s in its start state and resolves store.sock and the data dir.
 * Opens no fds. */
static int store_init(struct store *s)
{
    char dir[PATH_MAX];

    s->lfd = -1;
    s->hub_fd = -1;
    seglog_init(&s->log);
    s->max_segment_bytes = segment_max_bytes();
    s->retention_s = retention_seconds();
    if (cs370_run_dir(dir, sizeof(dir)) != 0 ||
        cs370_sock_path(s->sock_path, sizeof(s->sock_path), dir, CS370_STORE_SOCK) != 0 ||
        data_dir(s->data_dir, sizeof(s->data_dir)) != 0)
        return -1;
    return 0;
}

/* Takes a fresh boot_id, repairs the previous boot's segment if needed,
 * opens the new one, and sweeps for segments past retention. Disk full is
 * not fatal: the log is left in state FULL and the store runs without
 * appending. Returns -1 only for other failures. */
static int store_open_log(struct store *s)
{
    if (seglog_next_boot_id(s->data_dir, &s->boot_id) != 0) {
        if (errno != ENOSPC)
            return -1;
        /* No boot_id means no segment to open; mark the log full by hand. */
        s->log.state = SEGLOG_FULL;
        s->log.err = ENOSPC;
        fprintf(stderr, "store ENOSPC: boot_id update failed, appends stopped\n");
        return 0;
    }
    /* Best effort: a stale segment left by a crashed prior boot must never
     * keep this one from starting. seglog_recover() logs its own failures. */
    if (s->boot_id > 1)
        seglog_recover(s->data_dir, s->boot_id - 1);
    if (seglog_open(&s->log, s->data_dir, s->boot_id, wall_s(), s->seg_name,
                    sizeof(s->seg_name)) != 0) {
        s->seg_name[0] = '\0';
        return s->log.state == SEGLOG_FULL ? 0 : -1;
    }
    store_retain(s);
    return 0;
}

static int install_signals(void)
{
    struct sigaction sa;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "store: pipe2: %s\n", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "store: sigaction: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Releases everything: hub connection, listener (unlinking store.sock), the
 * segment (final fdatasync; a failure there turns status 0 into 1), the
 * signal pipe. Safe on a partly started store. Returns the exit status and
 * logs it last. */
static int store_shutdown(struct store *s, int status)
{
    close_fd(&s->hub_fd, "hub");
    if (s->lfd >= 0) {
        close_fd(&s->lfd, "listener");
        if (unlink(s->sock_path) != 0 && errno != ENOENT)
            fprintf(stderr, "store: unlink %s: %s\n", s->sock_path, strerror(errno));
    }
    if (seglog_close(&s->log) != 0 && status == 0)
        status = 1;
    close_fd(&sig_pipe[0], "signal pipe");
    close_fd(&sig_pipe[1], "signal pipe");
    fprintf(stderr, "store exit status=%d appended=%" PRIu64 " rejected=%" PRIu64
                    " unstored=%" PRIu64 "\n",
            status, s->log.appended, s->rejected, s->unstored);
    return status;
}

/* init -> signals -> open log -> serve -> shutdown; cleanup runs on every path. */
int main(void)
{
    struct store *s = &store;
    int status = 1;

    if (store_init(s) != 0 || install_signals() != 0 || store_open_log(s) != 0)
        goto out;
    status = store_run(s);

out:
    return store_shutdown(s, status);
}
