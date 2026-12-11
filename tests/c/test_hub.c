/*
 * Integration test: runs the hub binary as a child process and plays both
 * of its peers, a sensord client on hub.sock and the store on store.sock.
 * The hub's stderr goes to hub.log in each case's run dir and is printed if
 * that case fails. Instead of sleeping and hoping, tests send SIGUSR1 and
 * wait for the heartbeat line to report the state they need.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "record.h"

#ifndef HUB_BIN
#error "build with -DHUB_BIN='\"path/to/hub\"' (the Makefile does)"
#endif

static int failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                               \
        }                                                             \
    } while (0)

#define TIMEOUT -2
#define MAX_TEST_CLIENTS 8 /* the hub's client limit */

static char base[] = "/tmp/cs370-test-hub-XXXXXX";
static char run_dir[256]; /* short /tmp path, so the joins below always fit */
static char hub_sock[PATH_MAX], store_sock[PATH_MAX], log_path[PATH_MAX];
static char status_path[PATH_MAX], status_tmp_path[PATH_MAX];

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static void use_run_dir(const char *name)
{
    snprintf(run_dir, sizeof(run_dir), "%s/%s", base, name);
    if (mkdir(run_dir, 0700) != 0)
        perror("mkdir run dir");
    setenv("CS370_RUN_DIR", run_dir, 1);
    snprintf(hub_sock, sizeof(hub_sock), "%s/%s", run_dir, CS370_HUB_SOCK);
    snprintf(store_sock, sizeof(store_sock), "%s/%s", run_dir, CS370_STORE_SOCK);
    snprintf(log_path, sizeof(log_path), "%s/hub.log", run_dir);
    snprintf(status_path, sizeof(status_path), "%s/status.json", run_dir);
    snprintf(status_tmp_path, sizeof(status_tmp_path), "%s/.status.json.tmp", run_dir);
}

static void finish_run_dir(int failures_before)
{
    if (failures != failures_before) {
        FILE *f = fopen(log_path, "r");
        char line[512];
        fprintf(stderr, "---- %s ----\n", log_path);
        while (f && fgets(line, sizeof(line), f))
            fputs(line, stderr);
        if (f)
            fclose(f);
        fprintf(stderr, "----\n");
    }
    unlink(log_path);
    unlink(store_sock);
    unlink(hub_sock);
    unlink(status_path);
    unlink(status_tmp_path); /* in case a test stopped the hub mid-write */
    if (rmdir(run_dir) != 0)
        perror("rmdir run dir");
}

/* Starts the hub with stdin and stdout on /dev/null and stderr in hub.log. A
 * nonzero nofile caps the hub's RLIMIT_NOFILE, to run it out of fds. */
static pid_t start_hub_nofile(rlim_t nofile)
{
    pid_t pid = fork();

    if (pid == 0) {
        int null = open("/dev/null", O_RDWR);
        int fd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (null < 0 || fd < 0 || dup2(null, STDIN_FILENO) < 0 ||
            dup2(null, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        /* Issue #59: the hub holds only 0-2 and its own fds. An inherited
         * stdin socket would show up in the issue #40 fd scan. */
        if (null > STDERR_FILENO)
            close(null);
        if (fd > STDERR_FILENO)
            close(fd);
        if (nofile) {
            struct rlimit rl = {nofile, nofile};
            if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
                _exit(127);
        }
        execl(HUB_BIN, "hub", (char *)NULL);
        _exit(127);
    }
    if (pid < 0)
        perror("fork");
    return pid;
}

static pid_t start_hub(void)
{
    return start_hub_nofile(0);
}

/* Exit status once the hub exits on its own within ms, else -1 (and it is
 * SIGKILLed so no child outlives the test). */
static int wait_exit(pid_t pid, int ms)
{
    int st;

    for (int i = 0; i < ms / 10; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        sleep_ms(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

/* SIGTERM, then the hub's exit status (-1 if it did not exit within 3 s). */
static int stop_hub(pid_t pid)
{
    if (pid <= 0)
        return -1;
    kill(pid, SIGTERM);
    return wait_exit(pid, 3000);
}

/* The hub needs a moment to create hub.sock. */
static int connect_hub(void)
{
    for (int i = 0; i < 300; i++) {
        int fd = cs370_connect(hub_sock);
        if (fd >= 0)
            return fd;
        sleep_ms(10);
    }
    return -1;
}

static int accept_timeout(int lfd, int ms)
{
    struct pollfd p = {.fd = lfd, .events = POLLIN};
    return poll(&p, 1, ms) == 1 ? cs370_accept(lfd) : -1;
}

/* 1 record, 0 EOF, -1 error, TIMEOUT. */
static int recv_timeout(int fd, struct cs370_record *r, int ms)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int rc = poll(&p, 1, ms);
    if (rc == 0)
        return TIMEOUT;
    if (rc < 0)
        return -1;
    return cs370_recv_record(fd, r);
}

static const char *read_log(void)
{
    static char buf[1 << 16];
    FILE *f = fopen(log_path, "r");
    size_t n = 0;

    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    return buf;
}

static int log_count(const char *needle)
{
    const char *p = read_log();
    int n = 0;

    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

static int log_has(const char *needle)
{
    return log_count(needle) > 0;
}

/* Waits up to ms for needle to appear in the log. */
static int wait_log(const char *needle, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if (log_has(needle))
            return 1;
        sleep_ms(10);
    }
    return 0;
}

struct hub_status {
    int clients;
    size_t queued;
    uint64_t dropped;
};

/* Asks the hub for a heartbeat (SIGUSR1) and parses the new line. */
static int hub_status(pid_t pid, struct hub_status *s)
{
    int before = log_count("hub alive ");

    kill(pid, SIGUSR1);
    for (int i = 0; i < 100 && log_count("hub alive ") <= before; i++)
        sleep_ms(10);
    if (log_count("hub alive ") <= before)
        return -1;

    const char *p = read_log(), *last = NULL;
    while ((p = strstr(p, "hub alive ")) != NULL)
        last = p++;
    return sscanf(last, "hub alive clients=%d queued=%zu dropped=%" SCNu64,
                  &s->clients, &s->queued, &s->dropped) == 3 ? 0 : -1;
}

/* Waits up to 5 s for min <= queued <= max with exactly `dropped` drops. */
static int wait_queued(pid_t pid, size_t min, size_t max, uint64_t dropped)
{
    struct hub_status s;

    for (int i = 0; i < 100; i++) {
        if (hub_status(pid, &s) == 0 && s.queued >= min && s.queued <= max &&
            s.dropped == dropped)
            return 1;
        sleep_ms(50);
    }
    return 0;
}

static struct cs370_record rec(uint32_t seq)
{
    struct cs370_record r;
    memset(&r, 0, sizeof(r));
    r.mono_ns = 1000000000ull + seq;
    r.seq = seq;
    r.wall_s = 1761600000u;
    r.lux = (float)seq;
    r.source = CS370_SOURCE_LIGHT;
    r.flags = CS370_FLAG_FAKE;
    cs370_record_seal(&r);
    return r;
}

static void send_range(int fd, uint32_t from, uint32_t to)
{
    for (uint32_t s = from; s < to; s++) {
        struct cs370_record r = rec(s);
        CHECK(cs370_send_record(fd, &r) == 0);
    }
}

/* Expects exactly records from..to-1, in order, each byte-identical. */
static void expect_range(int fd, uint32_t from, uint32_t to)
{
    for (uint32_t s = from; s < to; s++) {
        struct cs370_record got, want = rec(s);
        int rc = recv_timeout(fd, &got, 3000);
        CHECK(rc == 1);
        if (rc != 1)
            return;
        CHECK(memcmp(&got, &want, sizeof(got)) == 0);
        if (memcmp(&got, &want, sizeof(got)) != 0) {
            fprintf(stderr, "  expected seq %u, got seq %u\n", s, got.seq);
            return;
        }
    }
}

static void close_all(int *fds, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (fds[i] >= 0)
            close(fds[i]);
}

/* A sealed record for an arbitrary source/flags combination (rec() above is
 * fixed to a FAKE light record; the status.json tests need DHT records and
 * MISSING ones too). Sets temp_c/rh or lux per cs370_record_valid()'s
 * zero-fill rule unless flags has CS370_FLAG_MISSING. */
static struct cs370_record make_record(uint32_t seq, uint8_t source, uint8_t flags)
{
    struct cs370_record r;

    memset(&r, 0, sizeof(r));
    r.mono_ns = 1000000000ull + seq;
    r.seq = seq;
    r.wall_s = 1761600000u;
    r.source = source;
    r.flags = flags;
    if (!(flags & CS370_FLAG_MISSING)) {
        if (source == CS370_SOURCE_DHT) {
            r.temp_c = 250; /* 25.0 C */
            r.rh = 550;     /* 55.0 %RH */
        } else {
            r.lux = 42.0f;
        }
    }
    cs370_record_seal(&r);
    return r;
}

static int read_status_file(char *buf, size_t cap)
{
    FILE *f = fopen(status_path, "r");
    size_t n = 0;

    if (!f)
        return -1;
    n = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[n] = '\0';
    return 0;
}

static int status_has(const char *needle)
{
    char buf[2048];

    if (read_status_file(buf, sizeof(buf)) != 0)
        return 0;
    return strstr(buf, needle) != NULL;
}

/* Waits up to ms for needle to appear in status.json. */
static int wait_status(const char *needle, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if (status_has(needle))
            return 1;
        sleep_ms(10);
    }
    return 0;
}

/* How many unread records one SEQPACKET connection holds on this machine
 * (278 on the Pi; it depends on kernel buffer sizes). */
static int socket_capacity(void)
{
    char path[PATH_MAX];
    int lfd, cfd = -1, sfd = -1, n = -1;

    snprintf(path, sizeof(path), "%s/cap.sock", run_dir);
    lfd = cs370_listen(path);
    if (lfd < 0)
        return -1;
    cfd = cs370_connect(path);
    sfd = cfd >= 0 ? cs370_accept(lfd) : -1;
    if (sfd >= 0 && fcntl(cfd, F_SETFL, O_NONBLOCK) == 0) {
        struct cs370_record r = rec(0);
        n = 0;
        while (cs370_send_record(cfd, &r) == 0)
            n++;
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            n = -1;
    }
    if (sfd >= 0)
        close(sfd);
    if (cfd >= 0)
        close(cfd);
    close(lfd);
    unlink(path);
    return n;
}

/* The 48-hour soak needs memory in every heartbeat, not just event counts
 * (src/common/rss.h). The existing heartbeat sscanf (below) already stops
 * parsing before this field, so nothing else catches it silently being
 * dropped without a dedicated check. */
static void test_heartbeat_reports_rss(void)
{
    int before = failures;
    pid_t pid = -1;

    use_run_dir("heartbeat-rss");
    pid = start_hub();
    CHECK(pid > 0);
    if (pid > 0) {
        CHECK(wait_log("hub alive", 2000));
        CHECK(log_has(" rss_kb="));
    }
    CHECK(stop_hub(pid) == 0);
    finish_run_dir(before);
}

/* Store up from the start: records are forwarded unchanged, invalid ones are
 * rejected without dropping the client, two clients both get through, and
 * SIGTERM exits 0, unlinks hub.sock and closes the store connection. */
static void test_forward(void)
{
    int before = failures;
    int fds[4] = {-1, -1, -1, -1}; /* store listener, store conn, client 1, client 2 */
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("forward");
    fds[0] = cs370_listen(store_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_hub();
    fds[2] = connect_hub();
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[1] < 0 || fds[2] < 0)
        goto out;

    send_range(fds[2], 0, 5);
    expect_range(fds[1], 0, 5);

    /* Bad CRC, unknown source, wrong size: none reach the store, and the
     * same client's next record still does. */
    r = rec(100);
    r.crc32 ^= 1;
    CHECK(cs370_send_record(fds[2], &r) == 0);
    r = rec(101);
    r.source = CS370_SOURCE_COUNT;
    cs370_record_seal(&r);
    CHECK(cs370_send_record(fds[2], &r) == 0);
    CHECK(send(fds[2], "short", 5, MSG_NOSIGNAL) == 5);
    send_range(fds[2], 5, 6);
    expect_range(fds[1], 5, 6);
    CHECK(log_has("reason=crc"));
    CHECK(log_has("reason=source"));
    CHECK(log_has("reason=size"));
    /* Issue #44: lines name the fd as fd= and the sensor from the client's
     * last valid record (light here); the raw source byte is shown only
     * when the CRC passed. */
    CHECK(log_has("hub reject fd="));
    CHECK(log_has(" sensor=light reason=crc\n"));
    CHECK(log_has(" sensor=light reason=source source=2\n"));
    CHECK(log_has(" sensor=light reason=size\n"));
    CHECK(!log_has("src="));

    fds[3] = connect_hub();
    CHECK(fds[3] >= 0);
    if (fds[3] >= 0) {
        send_range(fds[3], 6, 7);
        expect_range(fds[1], 6, 7);
    }

    CHECK(stop_hub(pid) == 0);
    pid = -1;
    CHECK(access(hub_sock, F_OK) != 0);
    CHECK(recv_timeout(fds[1], &r, 1000) == 0);
    CHECK(log_has("hub alive"));

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 4);
    finish_run_dir(before);
}

/* Sends n records with a broken CRC. */
static void send_bad_crc(int fd, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        struct cs370_record r = rec(1000 + i);
        r.crc32 ^= 1;
        CHECK(cs370_send_record(fd, &r) == 0);
    }
}

/* Issue #41: a client flooding invalid records. 15 in a row are rejected but
 * the client stays (a valid record still gets through and resets its run);
 * only 8 reject lines are printed per 10 s window, the rest are summed up
 * when the window ends; 16 in a row get the client disconnected. */
static void test_reject_flood(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* store listener, store conn, client */
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("reject-flood");
    fds[0] = cs370_listen(store_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_hub();
    fds[2] = connect_hub();
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[1] < 0 || fds[2] < 0)
        goto out;

    send_bad_crc(fds[2], 15);
    send_range(fds[2], 0, 1);
    expect_range(fds[1], 0, 1); /* still connected after 15 */
    CHECK(log_count("hub reject fd=") == 8);

    send_bad_crc(fds[2], 16);
    CHECK(recv_timeout(fds[2], &r, 3000) == 0); /* hub closed it */
    CHECK(log_has("closing after 16 consecutive rejects"));
    CHECK(log_count("hub reject fd=") == 8);

    /* 31 rejects, 8 printed: the window's end reports the other 23. */
    CHECK(wait_log("hub reject suppressed n=23 in last 10 s\n", 12000));
    kill(pid, SIGUSR1);
    CHECK(wait_log("rejected=31 ", 1000));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* Store not up yet: records wait in the queue and arrive in order once the
 * store starts and the hub's backoff retry connects. */
static void test_store_late(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* client, store listener, store conn */
    pid_t pid = -1;

    use_run_dir("late");
    pid = start_hub();
    fds[0] = connect_hub();
    CHECK(pid > 0 && fds[0] >= 0);
    if (pid <= 0 || fds[0] < 0)
        goto out;

    send_range(fds[0], 0, 10);
    CHECK(wait_queued(pid, 10, 10, 0));
    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    fds[2] = accept_timeout(fds[1], 5000); /* retries at 0.5 s, 1.5 s, ... */
    CHECK(fds[2] >= 0);
    if (fds[2] >= 0)
        expect_range(fds[2], 0, 10);
    CHECK(log_has("hub store unavailable"));
    CHECK(log_has("hub store connected, queued="));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* Store dies mid-run: the hub notices, keeps what the client sends meanwhile,
 * reconnects when the store comes back, and delivers it all in order. */
static void test_store_restart(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* client, store listener, store conn */
    pid_t pid = -1;

    use_run_dir("restart");
    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    pid = start_hub();
    fds[0] = connect_hub();
    fds[2] = accept_timeout(fds[1], 3000);
    CHECK(pid > 0 && fds[0] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[0] < 0 || fds[2] < 0)
        goto out;

    send_range(fds[0], 0, 1);
    expect_range(fds[2], 0, 1);

    close(fds[2]);
    close(fds[1]);
    fds[1] = fds[2] = -1;
    unlink(store_sock);
    CHECK(wait_log("hub store lost", 3000));

    send_range(fds[0], 1, 6);
    CHECK(wait_queued(pid, 5, 5, 0));
    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    fds[2] = accept_timeout(fds[1], 5000);
    CHECK(fds[2] >= 0);
    if (fds[2] >= 0)
        expect_range(fds[2], 1, 6);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* A store that accepts and dies at once is retried with growing delays,
 * and the backoff resets only after a connection stayed up for the healthy
 * window (10 s), not on a delivered record. */
static void test_store_crash_loop(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* client, store listener, store conn */
    pid_t pid = -1;

    use_run_dir("crashloop");
    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    pid = start_hub();
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;

    for (int i = 0; i < 3; i++) {
        int s = accept_timeout(fds[1], 5000);
        CHECK(s >= 0);
        if (s < 0)
            goto out;
        close(s);
    }
    CHECK(wait_log("queued=0, retry in 2000 ms", 3000));
    CHECK(log_has("queued=0, retry in 500 ms"));
    CHECK(log_has("queued=0, retry in 1000 ms"));

    /* A record delivered on a connection that then dies at once does NOT
     * reset the backoff: the next retry is 4000 ms, not 500 ms. */
    fds[0] = connect_hub();
    fds[2] = accept_timeout(fds[1], 5000);
    CHECK(fds[0] >= 0 && fds[2] >= 0);
    if (fds[0] < 0 || fds[2] < 0)
        goto out;
    send_range(fds[0], 0, 1);
    expect_range(fds[2], 0, 1);
    close(fds[2]);
    fds[2] = -1;
    CHECK(wait_log("queued=0, retry in 4000 ms", 3000));
    CHECK(log_count("queued=0, retry in 500 ms") == 1);

    /* A connection that stays up past the healthy window resets the backoff
     * when it is lost. */
    fds[2] = accept_timeout(fds[1], 6000);
    CHECK(fds[2] >= 0);
    if (fds[2] < 0)
        goto out;
    sleep_ms(10500);
    close(fds[2]);
    fds[2] = -1;
    for (int i = 0; i < 300 && log_count("queued=0, retry in 500 ms") < 2; i++)
        sleep_ms(10);
    CHECK(log_count("queued=0, retry in 500 ms") == 2);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* Store connected but not reading: once its socket is full, the hub keeps
 * records in its queue (the EAGAIN/POLLOUT path) and delivers every one in
 * order when the store catches up. */
static void test_store_full(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* client, store listener, store conn */
    pid_t pid = -1;
    int cap;

    use_run_dir("full");
    cap = socket_capacity();
    CHECK(cap > 0);
    if (cap <= 0)
        goto out;
    uint32_t n = (uint32_t)cap + 100; /* overfills the socket, fits the 256-record queue */

    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    pid = start_hub();
    fds[0] = connect_hub();
    fds[2] = accept_timeout(fds[1], 3000);
    CHECK(pid > 0 && fds[0] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[0] < 0 || fds[2] < 0)
        goto out;

    send_range(fds[0], 0, n);
    CHECK(wait_queued(pid, 1, 256, 0)); /* queue in use while the store is up */
    expect_range(fds[2], 0, n);
    CHECK(wait_queued(pid, 0, 0, 0));
    CHECK(!log_has("hub store lost"));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* 300 records with the store down: the queue keeps the newest 256 (seq
 * 44..299), drops the oldest 44, and nothing else arrives. The drop line is
 * rate-limited: one at the first drop, one with the total on reconnect. */
static void test_overflow(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* client, store listener, store conn */
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("overflow");
    pid = start_hub();
    fds[0] = connect_hub();
    CHECK(pid > 0 && fds[0] >= 0);
    if (pid <= 0 || fds[0] < 0)
        goto out;

    send_range(fds[0], 0, 300);
    CHECK(wait_queued(pid, 256, 256, 44));
    fds[1] = cs370_listen(store_sock);
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;
    fds[2] = accept_timeout(fds[1], 10000);
    CHECK(fds[2] >= 0);
    if (fds[2] >= 0) {
        expect_range(fds[2], 44, 300);
        CHECK(recv_timeout(fds[2], &r, 300) == TIMEOUT);
    }
    CHECK(log_has("hub store drop n=1\n"));
    CHECK(log_has("hub store drop n=44\n"));
    CHECK(log_count("hub store drop n=") == 2);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 3);
    finish_run_dir(before);
}

/* Issue #44: with the store down for good, the final drop total of a burst
 * is logged once the 10 s drop-log interval has passed, without waiting for
 * a store reconnect or a heartbeat. */
static void test_drop_log_timer(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("drop-timer");
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    send_range(fd, 0, 300);
    CHECK(wait_queued(pid, 256, 256, 44));
    CHECK(log_has("hub store drop n=1\n"));
    CHECK(wait_log("hub store drop n=44\n", 12000));
    CHECK(log_count("hub store drop n=") == 2);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    finish_run_dir(before);
}

/* A 9th client is accepted and closed with a log line; the first 8 keep
 * working. Clients send one at a time, so the expected order is fixed. */
static void test_client_limit(void)
{
    int before = failures;
    int fds[11]; /* store listener, store conn, 9 clients */
    struct cs370_record r;
    pid_t pid = -1;

    for (int i = 0; i < 11; i++)
        fds[i] = -1;
    use_run_dir("limit");
    fds[0] = cs370_listen(store_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_hub();
    fds[2] = connect_hub();
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[1] < 0 || fds[2] < 0)
        goto out;

    for (uint32_t i = 0; i < 8; i++) {
        if (i > 0)
            fds[2 + i] = connect_hub();
        CHECK(fds[2 + i] >= 0);
        if (fds[2 + i] < 0)
            goto out;
        send_range(fds[2 + i], i, i + 1);
        expect_range(fds[1], i, i + 1);
    }

    fds[10] = connect_hub();
    CHECK(fds[10] >= 0);
    if (fds[10] >= 0)
        CHECK(recv_timeout(fds[10], &r, 3000) == 0); /* hub closed it */
    CHECK(log_has("hub client limit 8 reached"));

    send_range(fds[2], 8, 9);
    expect_range(fds[1], 8, 9);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 11);
    finish_run_dir(before);
}

/* Issue #43: with a low RLIMIT_NOFILE the hub runs out of fds before the
 * client limit, and accept() fails with EMFILE while the connection waits in
 * the backlog. The hub must pause the listener instead of spinning (a spin
 * logs "ipc: accept" thousands of times a second), keep serving, and accept
 * the waiting client once another client closes. Clients are connected until
 * the pause shows up, so the hub's exact fd count (ASan adds some) does not
 * matter. */
static void test_accept_emfile(void)
{
    int before = failures;
    int fds[MAX_TEST_CLIENTS];
    int n = 0;
    struct hub_status s;
    pid_t pid = -1;

    for (int i = 0; i < MAX_TEST_CLIENTS; i++)
        fds[i] = -1;
    use_run_dir("emfile");
    pid = start_hub_nofile(12);
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;
    while (n < MAX_TEST_CLIENTS) {
        fds[n] = connect_hub();
        CHECK(fds[n] >= 0);
        if (fds[n++] < 0)
            goto out;
        if (wait_log("hub accept paused", 300))
            break;
    }
    CHECK(log_has("hub accept paused"));
    if (!log_has("hub accept paused") || n < 2)
        goto out;

    /* n - 1 clients were accepted; fds[n - 1] waits in the backlog. */
    sleep_ms(1500);
    CHECK(log_count("ipc: accept") <= 4);
    CHECK(hub_status(pid, &s) == 0 && s.clients == n - 1);

    close(fds[0]);
    fds[0] = -1;
    CHECK(wait_log("hub accept resumed", 3000));
    send_range(fds[n - 1], 0, 1);
    CHECK(wait_queued(pid, 1, 1, 0));
    CHECK(hub_status(pid, &s) == 0 && s.clients == n - 1);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, MAX_TEST_CLIENTS);
    finish_run_dir(before);
}

/* Counts the hub's open sockets and how many of them lack O_NONBLOCK, by
 * reading /proc/<pid>/fd and /proc/<pid>/fdinfo (Linux, like the hub). The
 * fdinfo "flags:" line is octal. Returns the socket count, -1 if /proc cannot
 * be read. */
static int count_blocking_sockets(pid_t pid, int *blocking)
{
    char dir[64], path[384], target[64], line[128];
    int sockets = 0;
    DIR *d;
    struct dirent *e;

    *blocking = 0;
    snprintf(dir, sizeof(dir), "/proc/%d/fd", (int)pid);
    d = opendir(dir);
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        ssize_t n;
        FILE *f;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        n = readlink(path, target, sizeof(target) - 1);
        if (n < 0)
            continue;
        target[n] = '\0';
        if (strncmp(target, "socket:", 7) != 0)
            continue;
        sockets++;
        snprintf(path, sizeof(path), "/proc/%d/fdinfo/%s", (int)pid, e->d_name);
        f = fopen(path, "r");
        if (!f) {
            closedir(d);
            return -1;
        }
        while (fgets(line, sizeof(line), f)) {
            unsigned long flags;
            if (sscanf(line, "flags: %lo", &flags) == 1 && !(flags & O_NONBLOCK))
                (*blocking)++;
        }
        fclose(f);
    }
    closedir(d);
    return sockets;
}

/* Issue #40: every accepted client fd must be non-blocking, or one spurious
 * POLLIN would freeze the hub. A connected client that sends nothing must not
 * stop the heartbeat (SIGUSR1) or SIGTERM, and every socket the hub holds
 * (listener, store, clients) must have O_NONBLOCK set. */
static void test_client_nonblocking(void)
{
    int before = failures;
    int fds[4] = {-1, -1, -1, -1}; /* store listener, store conn, client 1, client 2 */
    struct hub_status s;
    int blocking = -1;
    pid_t pid = -1;

    use_run_dir("nonblock");
    fds[0] = cs370_listen(store_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_hub();
    fds[2] = connect_hub();
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0 && fds[2] >= 0);
    if (pid <= 0 || fds[1] < 0 || fds[2] < 0)
        goto out;
    fds[3] = connect_hub();
    CHECK(fds[3] >= 0);

    /* Both clients are idle; the hub must still answer. */
    s.clients = 0;
    for (int i = 0; i < 100 && s.clients != 2; i++) {
        if (hub_status(pid, &s) != 0)
            break;
        if (s.clients != 2)
            sleep_ms(20);
    }
    CHECK(s.clients == 2);

    /* listener + store + 2 clients, none of them blocking. */
    CHECK(count_blocking_sockets(pid, &blocking) >= 4);
    CHECK(blocking == 0);

    /* The idle second client does not hold up the first one's records. */
    send_range(fds[2], 0, 1);
    expect_range(fds[1], 0, 1);

    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    close_all(fds, 4);
    finish_run_dir(before);
}

/* SIGTERM with records queued: still exits 0 and says what it lost. */
static void test_shutdown_queued(void)
{
    int before = failures;
    int cfd = -1;
    pid_t pid = -1;

    use_run_dir("shutdown");
    pid = start_hub();
    cfd = connect_hub();
    CHECK(pid > 0 && cfd >= 0);
    if (pid > 0 && cfd >= 0) {
        send_range(cfd, 0, 5);
        CHECK(wait_queued(pid, 5, 5, 0));
        CHECK(stop_hub(pid) == 0);
        pid = -1;
        CHECK(log_has("hub exit with queued=5 undelivered"));
    }
    if (pid > 0)
        stop_hub(pid);
    if (cfd >= 0)
        close(cfd);
    finish_run_dir(before);
}

/* At startup, before any client ever connects, status.json already exists
 * and shows both sources dead (never sampled): null value, null age_s,
 * suspect/fake both false. */
static void test_status_startup(void)
{
    int before = failures;
    pid_t pid = -1;

    use_run_dir("status-startup");
    pid = start_hub();
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;

    CHECK(wait_status("\"generated_at\"", 2000));
    CHECK(status_has("\"dht\":{\"state\":\"dead\""));
    CHECK(status_has("\"light\":{\"state\":\"dead\""));
    CHECK(status_has("\"age_s\":null"));
    CHECK(status_has("\"value\":{\"temp_c\":null,\"rh\":null}"));
    CHECK(status_has("\"value\":{\"lux\":null}"));
    CHECK(!status_has("\"suspect\":true"));
    CHECK(!status_has("\"fake\":true"));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    finish_run_dir(before);
}

/* A valid DHT record makes status.json show dht live with the record's
 * value, while light (never sampled) stays dead. */
static void test_status_live_value(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-live");
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    struct cs370_record r = make_record(0, CS370_SOURCE_DHT, 0);
    CHECK(cs370_send_record(fd, &r) == 0);

    CHECK(wait_status("\"dht\":{\"state\":\"live\"", 2000));
    CHECK(status_has("\"value\":{\"temp_c\":25.0,\"rh\":55.0}"));
    CHECK(status_has("\"light\":{\"state\":\"dead\""));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    finish_run_dir(before);
}

/* docs/design/01-architecture.md: STALE fires the instant a source's
 * connection closes, even if its last sample is still fresh -- it does not
 * wait out the 3-period LIVE window. The last known value still shows,
 * since STALE (unlike DEAD) is not "nothing to show". */
static void test_status_disconnect_is_stale(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-disc");
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    struct cs370_record r = make_record(0, CS370_SOURCE_DHT, 0);
    CHECK(cs370_send_record(fd, &r) == 0);
    CHECK(wait_status("\"dht\":{\"state\":\"live\"", 2000));

    close(fd);
    fd = -1;
    CHECK(wait_log(" closed\n", 2000)); /* the hub noticed the close, not just the earlier connect */
    CHECK(wait_status("\"dht\":{\"state\":\"stale\"", 2000));
    CHECK(status_has("\"value\":{\"temp_c\":25.0,\"rh\":55.0}"));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    finish_run_dir(before);
}

/* A run of MISSING records does not refresh the LIVE window (it is not "a
 * valid, non-MISSING sample"), so a source whose sensord keeps failing every
 * read still goes stale and then dead on schedule even though its connection
 * stays open the whole time. The DEAD/period thresholds are overridden so
 * the test does not wait out the real 6 s/60 s defaults. */
static void test_status_dead_after_timeout(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-dead");
    /* The write cadence must shrink along with the thresholds: at the
     * default 1 Hz, a status.json write could easily land a whole second
     * after the LIVE window already closed, making the transition
     * unobservable. */
    setenv("CS370_HUB_STATUS_WRITE_NS", "20000000", 1); /* 20 ms */
    setenv("CS370_HUB_DHT_PERIOD_NS", "50000000", 1);   /* 50 ms: LIVE window 150 ms */
    setenv("CS370_HUB_DEAD_NS", "300000000", 1);         /* 300 ms */
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    struct cs370_record r = make_record(0, CS370_SOURCE_DHT, 0);
    CHECK(cs370_send_record(fd, &r) == 0);
    CHECK(wait_status("\"dht\":{\"state\":\"live\"", 2000));

    for (int i = 0; i < 5; i++) {
        struct cs370_record m = make_record(1 + (uint32_t)i, CS370_SOURCE_DHT,
                                            CS370_FLAG_MISSING);
        CHECK(cs370_send_record(fd, &m) == 0);
        sleep_ms(60);
    }
    CHECK(wait_status("\"dht\":{\"state\":\"dead\"", 2000));
    CHECK(status_has("\"value\":{\"temp_c\":null,\"rh\":null}"));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    unsetenv("CS370_HUB_STATUS_WRITE_NS");
    unsetenv("CS370_HUB_DHT_PERIOD_NS");
    unsetenv("CS370_HUB_DEAD_NS");
    finish_run_dir(before);
}

/* SUSPECT and FAKE pass straight through from the record's flags to
 * status.json. */
static void test_status_suspect_fake(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-flags");
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    struct cs370_record r =
        make_record(0, CS370_SOURCE_LIGHT, CS370_FLAG_SUSPECT | CS370_FLAG_FAKE);
    CHECK(cs370_send_record(fd, &r) == 0);

    CHECK(wait_status("\"light\":{\"state\":\"live\",\"suspect\":true,\"fake\":true", 2000));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    finish_run_dir(before);
}

/* The age-based half of STALE (docs/design/01-architecture.md): a source
 * whose connection stays open the whole time still goes stale once its last
 * good sample is older than 3 sample periods, distinct from
 * test_status_disconnect_is_stale's connection-closed half of the same rule. */
static void test_status_live_to_stale_by_age(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-age");
    setenv("CS370_HUB_STATUS_WRITE_NS", "20000000", 1); /* 20 ms */
    setenv("CS370_HUB_LIGHT_PERIOD_NS", "50000000", 1);  /* 50 ms: LIVE window 150 ms */
    pid = start_hub();
    fd = connect_hub();
    CHECK(pid > 0 && fd >= 0);
    if (pid <= 0 || fd < 0)
        goto out;

    struct cs370_record r = make_record(0, CS370_SOURCE_LIGHT, 0);
    CHECK(cs370_send_record(fd, &r) == 0);
    CHECK(wait_status("\"light\":{\"state\":\"live\"", 2000));

    /* Still connected, nothing more sent: the sample just ages past the
     * (overridden, tiny) LIVE window with no disconnect involved. */
    CHECK(wait_status("\"light\":{\"state\":\"stale\"", 2000));
    CHECK(status_has("\"value\":{\"lux\":42.000}"));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    unsetenv("CS370_HUB_STATUS_WRITE_NS");
    unsetenv("CS370_HUB_LIGHT_PERIOD_NS");
    finish_run_dir(before);
}

/* log_state_change (src/hub/main.c) prints one "hub <source> state X -> Y"
 * line whenever status_tick notices a transition, so a 48-hour soak's
 * injected fault shows degradation and recovery as an explicit log line,
 * not just something inferable from the client socket's own connect/close
 * lines. The never-sampled starting state must not itself be logged as a
 * fake transition, and a state that holds across several ticks must be
 * logged exactly once, not once per tick. Thresholds are overridden so the
 * full dead->live->stale->dead->live cycle fits in well under a second. */
static void test_status_transition_log(void)
{
    int before = failures;
    int fd = -1;
    pid_t pid = -1;

    use_run_dir("status-translog");
    setenv("CS370_HUB_STATUS_WRITE_NS", "20000000", 1); /* 20 ms */
    setenv("CS370_HUB_DHT_PERIOD_NS", "30000000", 1);   /* 30 ms: LIVE window 90 ms */
    /* DEAD_NS wide of the LIVE window on purpose: the STALE period in
     * between (DEAD_NS - 90 ms) has to survive a delayed status_tick
     * under load or ASan without the hub skipping straight from live to
     * dead, which would fail the live->stale check below for a timing
     * reason that has nothing to do with log_state_change itself. */
    setenv("CS370_HUB_DEAD_NS", "500000000", 1);         /* 500 ms */
    pid = start_hub();
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;

    CHECK(wait_status("\"dht\":{\"state\":\"dead\"", 2000));
    CHECK(!log_has("hub dht state")); /* never-sampled start: nothing to log yet */

    fd = connect_hub();
    CHECK(fd >= 0);
    if (fd < 0)
        goto out;
    struct cs370_record r = make_record(0, CS370_SOURCE_DHT, 0);
    CHECK(cs370_send_record(fd, &r) == 0);
    CHECK(wait_log("hub dht state dead -> live\n", 2000));

    close(fd);
    fd = -1;
    CHECK(wait_log("hub dht state live -> stale\n", 2000));
    CHECK(wait_log("hub dht state stale -> dead\n", 2000));

    fd = connect_hub();
    CHECK(fd >= 0);
    if (fd < 0)
        goto out;
    /* wait_log only checks presence, which the first connect already
     * satisfied -- wait for a second occurrence by count, the same idiom
     * log_count's other callers use. */
    int before_live = log_count("hub dht state dead -> live\n");
    struct cs370_record r2 = make_record(1, CS370_SOURCE_DHT, 0);
    CHECK(cs370_send_record(fd, &r2) == 0);
    for (int i = 0; i < 200 && log_count("hub dht state dead -> live\n") <= before_live; i++)
        sleep_ms(10);
    CHECK(log_count("hub dht state dead -> live\n") > before_live);

    /* Each transition logged exactly once, including the repeated
     * dead->live across both connects -- not once per status_tick that
     * still sees the same already-logged state. */
    CHECK(log_count("hub dht state dead -> live\n") == 2);
    CHECK(log_count("hub dht state live -> stale\n") == 1);
    CHECK(log_count("hub dht state stale -> dead\n") == 1);
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    if (fd >= 0)
        close(fd);
    unsetenv("CS370_HUB_STATUS_WRITE_NS");
    unsetenv("CS370_HUB_DHT_PERIOD_NS");
    unsetenv("CS370_HUB_DEAD_NS");
    finish_run_dir(before);
}

/* An invalid override (here 0, which env_override_u64 rejects same as an
 * out-of-range value) is logged and the default is kept, same as
 * src/store/main.c's env_override_u64 the hub's copy mirrors. */
static void test_status_env_override_invalid(void)
{
    int before = failures;
    pid_t pid = -1;

    use_run_dir("status-badenv");
    setenv("CS370_HUB_DEAD_NS", "0", 1);
    pid = start_hub();
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;

    CHECK(wait_log("hub: CS370_HUB_DEAD_NS=0 is not a number from 1 to", 2000));
    /* Rejected but not fatal: the hub still comes up and keeps writing
     * status.json on the (kept) default. */
    CHECK(wait_status("\"generated_at\"", 2000));
    CHECK(stop_hub(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_hub(pid);
    unsetenv("CS370_HUB_DEAD_NS");
    finish_run_dir(before);
}

/* An unusable run dir (group/other accessible) is a startup failure: exit 1
 * without creating hub.sock. */
static void test_startup_failure(void)
{
    int before = failures;
    pid_t pid = -1;

    use_run_dir("badstart");
    CHECK(chmod(run_dir, 0755) == 0);
    pid = start_hub();
    CHECK(pid > 0);
    if (pid > 0)
        CHECK(wait_exit(pid, 3000) == 1);
    CHECK(access(hub_sock, F_OK) != 0);
    CHECK(log_has("run dir must be mode 0700"));
    chmod(run_dir, 0700);
    finish_run_dir(before);
}

int main(void)
{
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }

    test_heartbeat_reports_rss();
    test_forward();
    test_reject_flood();
    test_store_late();
    test_store_restart();
    test_store_crash_loop();
    test_store_full();
    test_overflow();
    test_drop_log_timer();
    test_client_limit();
    test_client_nonblocking();
    test_accept_emfile();
    test_shutdown_queued();
    test_status_startup();
    test_status_live_value();
    test_status_disconnect_is_stale();
    test_status_dead_after_timeout();
    test_status_suspect_fake();
    test_status_live_to_stale_by_age();
    test_status_transition_log();
    test_status_env_override_invalid();
    test_startup_failure();

    if (rmdir(base) != 0)
        perror("rmdir test dir");

    if (failures == 0)
        puts("test_hub: ok");
    return failures ? 1 : 0;
}
