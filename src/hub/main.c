/*
 * hub: accepts sensord clients on $CS370_RUN_DIR/hub.sock, validates every
 * record, and forwards the valid ones to the store on store.sock, holding up
 * to 256 records while the store is down (docs/DESIGN.md section 1, IPC
 * contract). Per-source liveness and status.json arrive in a later change.
 *
 * Signals: SIGTERM/SIGINT stop it; SIGUSR1 prints a heartbeat line now.
 * Exit codes: 0 after SIGTERM/SIGINT, 1 on a startup, poll or clock failure.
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
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "queue.h"
#include "record.h"

#define MAX_CLIENTS  8
#define NS_PER_MS    1000000ull
#define HEARTBEAT_NS (30ull * 1000000000ull) /* CLAUDE.md: heartbeat within 60 s */
#define DROP_LOG_NS  (10ull * 1000000000ull) /* at most one drop line per 10 s */
/* A store connection must survive this long before a loss resets the retry
 * backoff. Longer than any crash-loop cycle we expect, shorter than the 60 s
 * heartbeat deadline. */
#define STORE_HEALTHY_NS (10ull * 1000000000ull)

/* Fixed pollfd slots; the store (when connected) and the clients follow. */
enum { SLOT_SIG, SLOT_LISTEN, SLOT_FIRST_DYNAMIC };
#define POLL_MAX (SLOT_FIRST_DYNAMIC + 1 + MAX_CLIENTS)

struct hub {
    int lfd;
    int clients[MAX_CLIENTS];
    int store_fd;
    struct hub_queue q;
    struct cs370_backoff backoff;
    uint64_t next_connect_ns;
    uint64_t store_connected_ns; /* when store_fd was opened; used by store_lost() to
                                  * decide whether the connection was healthy */
    uint64_t next_heartbeat_ns;
    uint64_t last_drop_log_ns;
    uint64_t logged_dropped;
    uint64_t rejected;
    char hub_path[PATH_MAX];
    char store_path[PATH_MAX];
};

/* One poll() round: which pollfd is the store and which slot each client
 * pollfd belongs to. */
struct pollset {
    struct pollfd pfd[POLL_MAX];
    int slot_at[POLL_MAX];
    int nfds;
    int store_idx; /* -1 when the store is not connected */
    int first_client;
};

static struct hub hub; /* static: the queue is 8 KiB */
static int sig_pipe[2] = {-1, -1};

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

static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "hub: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        fprintf(stderr, "hub: fcntl O_NONBLOCK: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Returns the delay chosen, in ms. */
static uint32_t schedule_connect(struct hub *h, uint64_t now)
{
    uint32_t d = cs370_backoff_next(&h->backoff);

    h->next_connect_ns = now + d * NS_PER_MS;
    return d;
}

/* Logs the drop total, at most once per DROP_LOG_NS unless forced. */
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
 * See store_lost() for when the backoff is reset. */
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

/* The store never sends anything; readable means it closed or errored. */
static void handle_store(struct hub *h, short revents, uint64_t now)
{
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

/* Only called for a record cs370_record_valid() rejected. */
static const char *reject_reason(const struct cs370_record *r)
{
    if (r->crc32 != crc32_of(r, offsetof(struct cs370_record, crc32)))
        return "crc";
    if (r->source >= CS370_SOURCE_COUNT)
        return "source";
    return "invalid";
}

static void handle_client(struct hub *h, int slot, uint64_t now)
{
    struct cs370_record r;
    int fd = h->clients[slot];
    int n = cs370_recv_record(fd, &r);

    if (n == 1) {
        if (!cs370_record_valid(&r)) {
            h->rejected++;
            fprintf(stderr, "hub reject src=%d reason=%s\n", fd, reject_reason(&r));
            return;
        }
        if (hub_queue_push(&h->q, &r))
            log_drops(h, now, 0);
        flush(h, now);
        return;
    }
    if (n == 0) {
        fprintf(stderr, "hub client src=%d closed\n", fd);
        close_fd(&h->clients[slot], "client");
        return;
    }
    if (errno == EMSGSIZE) {
        h->rejected++;
        fprintf(stderr, "hub reject src=%d reason=size\n", fd);
        return;
    }
    if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
        return;
    fprintf(stderr, "hub client src=%d recv: %s, closing\n", fd, strerror(errno));
    close_fd(&h->clients[slot], "client");
}

static void handle_accept(struct hub *h)
{
    int fd = cs370_accept(h->lfd);

    if (fd < 0)
        return; /* logged by cs370_accept unless EAGAIN/EINTR */
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (h->clients[i] < 0) {
            h->clients[i] = fd;
            fprintf(stderr, "hub client src=%d connected\n", fd);
            return;
        }
    }
    fprintf(stderr, "hub client limit %d reached, refusing src=%d\n", MAX_CLIENTS, fd);
    close_fd(&fd, "client");
}

static void heartbeat(struct hub *h, uint64_t now)
{
    int clients = 0;

    for (int i = 0; i < MAX_CLIENTS; i++)
        clients += h->clients[i] >= 0;
    fprintf(stderr,
            "hub alive clients=%d queued=%zu dropped=%" PRIu64 " rejected=%" PRIu64
            " store=%s\n",
            clients, h->q.len, h->q.dropped, h->rejected,
            h->store_fd >= 0 ? "up" : "down");
    h->next_heartbeat_ns = now + HEARTBEAT_NS;
}

/* Drains the signal pipe. Returns 1 if a stop signal arrived. SIGUSR1
 * prints a heartbeat (handy on the Pi, and lets tests read the hub's state
 * without sleeping). */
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

static void build_pollset(const struct hub *h, struct pollset *ps)
{
    int n = SLOT_FIRST_DYNAMIC;

    ps->pfd[SLOT_SIG] = (struct pollfd){.fd = sig_pipe[0], .events = POLLIN};
    ps->pfd[SLOT_LISTEN] = (struct pollfd){.fd = h->lfd, .events = POLLIN};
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

static int poll_timeout_ms(const struct hub *h, uint64_t now)
{
    uint64_t next = h->next_heartbeat_ns;

    if (h->store_fd < 0 && h->next_connect_ns < next)
        next = h->next_connect_ns;
    if (next <= now)
        return 0;
    uint64_t ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

int main(void)
{
    struct hub *h = &hub;
    struct pollset ps;
    char dir[PATH_MAX];
    struct sigaction sa;
    int status = 1;
    uint64_t now;

    h->lfd = -1;
    h->store_fd = -1;
    for (int i = 0; i < MAX_CLIENTS; i++)
        h->clients[i] = -1;
    hub_queue_init(&h->q);
    cs370_backoff_reset(&h->backoff);

    if (cs370_run_dir(dir, sizeof(dir)) != 0 ||
        cs370_sock_path(h->hub_path, sizeof(h->hub_path), dir, CS370_HUB_SOCK) != 0 ||
        cs370_sock_path(h->store_path, sizeof(h->store_path), dir, CS370_STORE_SOCK) != 0)
        goto out;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "hub: pipe2: %s\n", strerror(errno));
        goto out;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "hub: sigaction: %s\n", strerror(errno));
        goto out;
    }

    h->lfd = cs370_listen(h->hub_path);
    if (h->lfd < 0 || set_nonblock(h->lfd) != 0)
        goto out;

    fprintf(stderr, "hub start listen=%s store=%s\n", h->hub_path, h->store_path);
    now = now_ns();
    heartbeat(h, now);
    store_try_connect(h, now);

    for (;;) {
        build_pollset(h, &ps);
        int rc = poll(ps.pfd, (nfds_t)ps.nfds, poll_timeout_ms(h, now_ns()));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "hub: poll: %s\n", strerror(errno));
            goto out;
        }
        now = now_ns();

        if ((ps.pfd[SLOT_SIG].revents & POLLIN) && handle_signals(h, now))
            break;
        if (ps.store_idx >= 0 && ps.pfd[ps.store_idx].revents)
            handle_store(h, ps.pfd[ps.store_idx].revents, now);
        for (int k = ps.first_client; k < ps.nfds; k++)
            if (ps.pfd[k].revents)
                handle_client(h, ps.slot_at[k], now);
        if (ps.pfd[SLOT_LISTEN].revents & POLLIN)
            handle_accept(h);
        if (h->store_fd < 0 && now >= h->next_connect_ns)
            store_try_connect(h, now);
        if (now >= h->next_heartbeat_ns)
            heartbeat(h, now);
    }

    flush(h, now_ns()); /* best effort; the store may be slow or gone */
    if (h->q.len)
        fprintf(stderr, "hub exit with queued=%zu undelivered\n", h->q.len);
    status = 0;

out:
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
    return status;
}
