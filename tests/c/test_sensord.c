/*
 * Integration test: runs the sensord binary as a child process and plays
 * the hub on hub.sock. sensord's stderr goes to sensord.log in each case's
 * run dir and is printed if that case fails. Tests send SIGUSR1 and wait
 * for the heartbeat line instead of sleeping where they can.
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "ipc.h"
#include "record.h"

#ifndef SENSORD_BIN
#error "build with -DSENSORD_BIN='\"path/to/sensord\"' (the Makefile does)"
#endif

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#define TIMEOUT -2

static char base[] = "/tmp/cs370-test-sensord-XXXXXX";
static char run_dir[256];
static char hub_sock[PATH_MAX], log_path[PATH_MAX];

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
    setenv("CS370_FAKE_SENSORS", "1", 1);
    snprintf(hub_sock, sizeof(hub_sock), "%s/%s", run_dir, CS370_HUB_SOCK);
    snprintf(log_path, sizeof(log_path), "%s/sensord.log", run_dir);
}

/* Removes a fake-iio-tree subdirectory a dht test built under run_dir, so
 * finish_run_dir()'s rmdir(run_dir) finds it empty. A manual
 * opendir/unlink/rmdir walk avoids a shell and its quoting rules; these
 * trees are shallow (one level of device subdirs), so recursion depth is
 * not a concern. */
static void remove_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d) {
        perror("remove_tree opendir");
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char path[PATH_MAX];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path))
            continue;
        if (lstat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            remove_tree(path);
        else if (unlink(path) != 0)
            perror("remove_tree unlink");
    }
    closedir(d);
    if (rmdir(dir) != 0)
        perror("remove_tree rmdir");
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
    unlink(hub_sock);
    if (rmdir(run_dir) != 0)
        perror("rmdir run dir");
}

static pid_t start_sensord(const char *src)
{
    pid_t pid = fork();

    if (pid == 0) {
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        execl(SENSORD_BIN, "sensord", src, (char *)NULL);
        _exit(127);
    }
    if (pid < 0)
        perror("fork");
    return pid;
}

/* Exit status once the child exits on its own within ms, else -1 (and it is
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

static int stop_sensord(pid_t pid)
{
    if (pid <= 0)
        return -1;
    kill(pid, SIGTERM);
    return wait_exit(pid, 3000);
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

static int wait_log(const char *needle, int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        if (log_has(needle))
            return 1;
        sleep_ms(10);
    }
    return 0;
}

struct sensord_status {
    uint64_t sent, dropped;
    char hub[8];
};

/* Asks sensord for a heartbeat (SIGUSR1) and parses the new line. */
static int sensord_status(pid_t pid, struct sensord_status *s)
{
    int before = log_count(" alive ");

    kill(pid, SIGUSR1);
    for (int i = 0; i < 100 && log_count(" alive ") <= before; i++)
        sleep_ms(10);
    if (log_count(" alive ") <= before)
        return -1;

    const char *p = read_log(), *last = NULL;
    while ((p = strstr(p, " alive ")) != NULL)
        last = p++;
    return sscanf(last, " alive sent=%" SCNu64 " dropped=%" SCNu64 " hub=%7s", &s->sent,
                  &s->dropped, s->hub) == 3
               ? 0
               : -1;
}

static int wait_dropped(pid_t pid, uint64_t min)
{
    struct sensord_status s;

    for (int i = 0; i < 100; i++) {
        if (sensord_status(pid, &s) == 0 && s.dropped >= min)
            return 1;
        sleep_ms(50);
    }
    return 0;
}

/* The 48-hour soak needs memory in every heartbeat, not just event counts
 * (src/common/rss.h). sensord_status()'s sscanf (above) already stops
 * parsing before this field, so nothing else catches it silently being
 * dropped without a dedicated check. No hub needed: the heartbeat reports
 * hub=down either way. */
static void test_heartbeat_reports_rss(void)
{
    int before = failures;
    pid_t pid = -1;
    struct sensord_status s;

    use_run_dir("heartbeat-rss");
    pid = start_sensord("dht");
    CHECK(pid > 0);
    /* "sensord dht start" is the first line sensord_run() prints, and
     * main() only reaches sensord_run() after install_signals() already
     * succeeded -- sending SIGUSR1 any earlier risks the window between
     * execve() returning and the new image's own sigaction() call, where
     * SIGUSR1's default action (terminate) still applies. */
    for (int i = 0; i < 200 && !log_has("sensord dht start"); i++)
        sleep_ms(10);
    CHECK(log_has("sensord dht start"));
    if (pid > 0) {
        CHECK(sensord_status(pid, &s) == 0);
        CHECK(log_has(" rss_kb="));
        CHECK(stop_sensord(pid) == 0);
        pid = -1;
    }
    if (pid > 0)
        stop_sensord(pid);
    finish_run_dir(before);
}

/* The hub is up from the start: every record received is valid, carries
 * FAKE, has the right source, and seq is consecutive from 0. light runs
 * fast enough (2 Hz) that a short test sees several of them. */
static void test_fake_light_valid_and_consecutive(void)
{
    int before = failures;
    int fds[2] = {-1, -1}; /* hub listener, accepted sensord connection */
    struct cs370_record r;
    pid_t pid = -1;
    uint32_t want_seq = 0;

    use_run_dir("light-valid");
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_sensord("light");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    for (int i = 0; i < 5; i++) {
        int rc = recv_timeout(fds[1], &r, 3000);
        CHECK(rc == 1);
        if (rc != 1)
            goto out;
        CHECK(cs370_record_valid(&r));
        CHECK(r.flags & CS370_FLAG_FAKE);
        CHECK(r.source == CS370_SOURCE_LIGHT);
        CHECK(r.temp_c == 0 && r.rh == 0);
        CHECK(r.lux >= 0.0f);
        CHECK(r.seq == want_seq);
        want_seq++;
    }
    CHECK(stop_sensord(pid) == 0);
    pid = -1;
    CHECK(log_has("sensord light exit status=0"));

out:
    if (pid > 0)
        stop_sensord(pid);
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

/* Same, for dht: temp_c/rh are set, lux stays zero, and the slower 0.5 Hz
 * rate is respected (2 records take at least ~1.9 s, not a burst). */
static void test_fake_dht_valid_and_rate(void)
{
    int before = failures;
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;
    struct timespec t0, t1;

    use_run_dir("dht-valid");
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint32_t seq = 0; seq < 2; seq++) {
        int rc = recv_timeout(fds[1], &r, 5000);
        CHECK(rc == 1);
        if (rc != 1)
            goto out;
        CHECK(cs370_record_valid(&r));
        CHECK(r.flags & CS370_FLAG_FAKE);
        CHECK(r.source == CS370_SOURCE_DHT);
        CHECK(r.lux == 0.0f);
        CHECK(r.seq == seq);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    CHECK(elapsed >= 1.8); /* 0.5 Hz: the 2nd sample is ~2 s after the 1st */

    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

/* No hub at startup: sensord keeps sampling, drops and counts every one,
 * and logs "hub lost, dropped=". Once the hub appears, it reconnects and
 * resumes, leaving a visible seq gap (the dropped samples are never sent). */
static void test_hub_absent_then_appears(void)
{
    int before = failures;
    int fds[2] = {-1, -1};
    struct cs370_record first;
    pid_t pid = -1;

    use_run_dir("hub-late");
    pid = start_sensord("light"); /* 2 Hz, so drops accumulate quickly */
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;

    /* Wait for sensord to actually be running (past install_signals())
     * before the first SIGUSR1: sent any earlier, its default disposition
     * (terminate) would kill a process that has not installed a handler
     * for it yet. */
    CHECK(wait_log("sensord light start hub=", 3000));
    CHECK(wait_dropped(pid, 2));
    CHECK(wait_log("sensord light hub lost, dropped=", 3000));

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    fds[1] = accept_timeout(fds[0], 10000); /* backoff: first retry at 0.5 s */
    CHECK(fds[1] >= 0);
    if (fds[1] < 0)
        goto out;

    int rc = recv_timeout(fds[1], &first, 3000);
    CHECK(rc == 1);
    if (rc == 1) {
        CHECK(cs370_record_valid(&first));
        CHECK(first.seq > 0); /* some earlier seq was dropped, never sent */
    }
    CHECK(log_has("sensord light hub connected"));
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

/* The hub disappears mid-run: sensord notices (its send fails), keeps
 * sampling and counting drops, and reconnects once the hub comes back. */
static void test_hub_restart(void)
{
    int before = failures;
    int fds[3] = {-1, -1, -1}; /* hub listener, first conn, second conn */
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("hub-restart");
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    pid = start_sensord("light");
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(pid > 0 && fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    CHECK(recv_timeout(fds[1], &r, 3000) == 1); /* at least one record flows */

    close(fds[1]);
    fds[1] = -1;

    CHECK(wait_dropped(pid, 1));
    fds[2] = accept_timeout(fds[0], 10000);
    CHECK(fds[2] >= 0);
    if (fds[2] >= 0)
        CHECK(recv_timeout(fds[2], &r, 3000) == 1);
    CHECK(log_has("sensord light hub lost, dropped="));
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    if (fds[2] >= 0)
        close(fds[2]);
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

/* SIGTERM exits 0 even with no hub ever connected. */
static void test_clean_exit_no_hub(void)
{
    int before = failures;
    pid_t pid;

    use_run_dir("no-hub");
    pid = start_sensord("dht");
    CHECK(pid > 0);
    if (pid > 0) {
        sleep_ms(200);
        CHECK(stop_sensord(pid) == 0);
    }
    finish_run_dir(before);
}

/* A bad command line exits 2 without touching the run dir. */
static void test_bad_args(void)
{
    int before = failures;
    pid_t pid;

    use_run_dir("badargs");
    pid = start_sensord("bogus");
    CHECK(pid > 0);
    if (pid > 0)
        CHECK(wait_exit(pid, 3000) == 2);
    CHECK(access(hub_sock, F_OK) != 0);
    finish_run_dir(before);
}

static void write_iio_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "w");

    CHECK(f != NULL);
    if (f) {
        fputs(content, f);
        fclose(f);
    }
}

/* Builds <iio_base>/iio:device0 as one fake dht11 IIO device directory
 * with the given channel contents, as dht_iio_find()/dht_iio_read()
 * expect, for a CS370_FAKE_SENSORS=0 + CS370_DHT_IIO_BASE test. */
static void write_dht_device(const char *iio_base, const char *temp, const char *rh)
{
    char dev_dir[340], path[380];

    snprintf(dev_dir, sizeof(dev_dir), "%s/iio:device0", iio_base);
    if (mkdir(iio_base, 0700) != 0 || mkdir(dev_dir, 0700) != 0)
        perror("mkdir fake iio tree");
    snprintf(path, sizeof(path), "%s/name", dev_dir);
    write_iio_file(path, "dht11@4\n");
    snprintf(path, sizeof(path), "%s/in_temp_input", dev_dir);
    write_iio_file(path, temp);
    snprintf(path, sizeof(path), "%s/in_humidityrelative_input", dev_dir);
    write_iio_file(path, rh);
}

/* Rewrites or removes one channel file of a device write_dht_device()
 * already built, so a test can change or "unplug" a reading mid-run; NULL
 * content unlinks the file instead of writing it. */
static void set_dht_channel(const char *iio_base, const char *channel, const char *content)
{
    char path[380];

    snprintf(path, sizeof(path), "%s/iio:device0/%s", iio_base, channel);
    if (content)
        write_iio_file(path, content);
    else
        CHECK(unlink(path) == 0);
}

/* 1 if pid is still running (has not exited or been reaped). */
static int still_running(pid_t pid)
{
    int st;

    return pid > 0 && waitpid(pid, &st, WNOHANG) == 0;
}

/* CS370_FAKE_SENSORS=0 for dht with no matching iio device (CS370_DHT_IIO_BASE
 * points at an empty temp dir, standing in for a Pi with no dht11 overlay
 * loaded). Issue #81: this is not a startup failure any more. sensord logs
 * the failure-mode-table line, stays up, and sends a sealed MISSING record
 * every period (so the hub can mark DHT dead), retrying the search with
 * backoff rather than on every sample; SIGTERM still exits 0. (This test
 * used to require exit 1; the required behavior changed, see DESIGN.md's
 * failure-mode table.) */
static void test_dht_real_no_device(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-no-device");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    if (mkdir(iio_base, 0700) != 0)
        perror("mkdir iio_base");
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    /* Two periods (0.5 Hz): two MISSING records, consecutive seq. */
    for (uint32_t i = 0; i < 2; i++) {
        int rc = recv_timeout(fds[1], &r, 5000);
        CHECK(rc == 1);
        if (rc != 1)
            goto out;
        CHECK(cs370_record_valid(&r));
        CHECK(r.source == CS370_SOURCE_DHT);
        CHECK(r.flags & CS370_FLAG_MISSING);
        CHECK(r.temp_c == 0 && r.rh == 0);
        CHECK(r.seq == i);
    }
    CHECK(still_running(pid));
    CHECK(log_has("sensord dht no iio device errno="));
    /* Backoff: at most one search per sample after the first, never a
     * burst (init + 2 samples = 3 attempts at the very most). */
    CHECK(log_count("sensord dht no iio device") <= 3);
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* Light's equivalent of test_dht_real_no_device: CS370_FAKE_SENSORS=0
 * with CS370_LIGHT_I2C_BUS pointed at a path that does not exist at all
 * (standing in for a Pi with no TSL2591 wired up). sensord stays up and
 * sends MISSING records at 2 Hz, but retries light_i2c_init() with backoff
 * (500 ms, 1 s, 2 s, ...), so after four samples (~1.6 s) there have been
 * at most three `light err ... step=init` lines; retrying on every sample,
 * as before issue #81, would log five. Checking that no fd leaked from an
 * init step that opens one first and fails later is done at the unit
 * level, directly against light_i2c_init() in test_light_i2c.c. */
static void test_light_real_no_device(void)
{
    int before = failures;
    char bad_bus[340];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("light-no-device");
    snprintf(bad_bus, sizeof(bad_bus), "%s/no-such-i2c-bus", run_dir);
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_LIGHT_I2C_BUS", bad_bus, 1);
    pid = start_sensord("light");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    for (uint32_t i = 0; i < 4; i++) {
        int rc = recv_timeout(fds[1], &r, 3000);
        CHECK(rc == 1);
        if (rc != 1)
            goto out;
        CHECK(cs370_record_valid(&r));
        CHECK(r.source == CS370_SOURCE_LIGHT);
        CHECK(r.flags & CS370_FLAG_MISSING);
        CHECK(r.lux == 0.0f);
        CHECK(r.seq == i);
    }
    CHECK(still_running(pid));
    CHECK(log_has("light err errno="));
    CHECK(log_count("step=init") <= 3);
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_LIGHT_I2C_BUS");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

/* Issue #81's other half: a dht11 device that shows up after sensord
 * started (overlay loaded late, sensor plugged in) is picked up by the
 * backed-off search, with no restart: MISSING records first, then a real
 * reading. The tree is built under a staging name and rename()d into
 * place, so sensord never sees a half-written device. */
static void test_dht_device_appears_later(void)
{
    int before = failures;
    char iio_base[300], stage[310];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;
    int rc, got_reading = 0;

    use_run_dir("dht-appears");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    snprintf(stage, sizeof(stage), "%s/iio.stage", run_dir);
    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1); /* does not exist yet */
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    rc = recv_timeout(fds[1], &r, 5000);
    CHECK(rc == 1);
    if (rc != 1)
        goto out;
    CHECK(r.flags & CS370_FLAG_MISSING);

    write_dht_device(stage, "19800\n", "46000\n");
    CHECK(rename(stage, iio_base) == 0);
    for (int i = 0; i < 4 && !got_reading; i++) {
        rc = recv_timeout(fds[1], &r, 5000);
        if (rc != 1)
            break;
        CHECK(cs370_record_valid(&r));
        if (!(r.flags & CS370_FLAG_MISSING)) {
            CHECK(r.temp_c == 198 && r.rh == 460);
            got_reading = 1;
        }
    }
    CHECK(got_reading);
    CHECK(log_has("sensord dht iio device found"));
    CHECK(still_running(pid));
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    if (access(iio_base, F_OK) == 0)
        remove_tree(iio_base);
    if (access(stage, F_OK) == 0)
        remove_tree(stage);
    finish_run_dir(before);
}

/* CS370_FAKE_SENSORS=0 for dht with a fake iio tree standing in for a real
 * dht11@4 device: readings flow end to end (non-FAKE, valid, consecutive
 * seq) to the hub exactly as the fake-sensor tests already check for the
 * fake path, proving the real backend is wired into the same pipeline. A
 * channel file that starts failing (removed mid-run, as a real unplug
 * would show up) becomes MISSING records instead of stopping the daemon. */
static void test_dht_real_end_to_end(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-real");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    /* 19.8 degC/46 %RH: real Pi evidence, DESIGN.md section 5 */
    write_dht_device(iio_base, "19800\n", "46000\n");

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    int rc = recv_timeout(fds[1], &r, 5000);
    CHECK(rc == 1);
    if (rc == 1) {
        CHECK(cs370_record_valid(&r));
        CHECK(!(r.flags & CS370_FLAG_FAKE));
        CHECK(!(r.flags & (CS370_FLAG_MISSING | CS370_FLAG_SUSPECT)));
        CHECK(r.source == CS370_SOURCE_DHT);
        CHECK(r.temp_c == 198);
        CHECK(r.rh == 460);
        CHECK(r.seq == 0);
    }

    /* The sensor "unplugs": the temp channel file disappears. Some
     * sample soon becomes MISSING, not a crash or a stuck daemon -- not
     * necessarily the very next one: the unlink above can race a sample
     * already in flight on a slow or loaded machine (ASan, a busy CI
     * box), so poll a few periods instead of asserting on seq==1. */
    set_dht_channel(iio_base, "in_temp_input", NULL);
    int missing_seen = 0;
    for (int i = 0; i < 5 && !missing_seen; i++) {
        rc = recv_timeout(fds[1], &r, 5000);
        if (rc != 1)
            break;
        CHECK(cs370_record_valid(&r));
        if (r.flags & CS370_FLAG_MISSING) {
            CHECK(r.temp_c == 0 && r.rh == 0);
            missing_seen = 1;
        }
    }
    CHECK(missing_seen);
    CHECK(log_has("dht miss n=1"));
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* A reading outside DESIGN.md section 4's absolute bounds (here, well
 * above 50 degC) is SUSPECT from the very first sample -- no previous
 * reading is needed for the absolute-value half of dht_suspect(). Still
 * a valid, non-MISSING record: SUSPECT means "shown but flagged", not
 * "discarded". */
static void test_dht_suspect_absolute(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-suspect-abs");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    write_dht_device(iio_base, "60000\n", "46000\n"); /* 60 degC: above the 50 degC bound */

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    if (recv_timeout(fds[1], &r, 5000) == 1) {
        CHECK(cs370_record_valid(&r));
        CHECK(!(r.flags & CS370_FLAG_MISSING));
        CHECK(r.flags & CS370_FLAG_SUSPECT);
        CHECK(r.temp_c == 600);
    }
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* A reading that is itself plausible but jumps more than DESIGN.md
 * section 4's 5 degC step from the previous good sample is SUSPECT on
 * the rate-of-change half of dht_suspect(), which only applies once a
 * previous reading exists (have_last_dht). */
static void test_dht_suspect_rate_of_change(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-suspect-roc");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    write_dht_device(iio_base, "20000\n", "46000\n"); /* baseline: 20.0 degC */

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    if (recv_timeout(fds[1], &r, 5000) == 1) {
        CHECK(!(r.flags & (CS370_FLAG_MISSING | CS370_FLAG_SUSPECT)));
        CHECK(r.temp_c == 200);
    }

    /* 26.0 degC: a 6 degC jump from the 20.0 degC baseline, over the
     * 5 degC step bound, while still well inside the absolute bounds. */
    set_dht_channel(iio_base, "in_temp_input", "26000\n");
    if (recv_timeout(fds[1], &r, 5000) == 1) {
        CHECK(cs370_record_valid(&r));
        CHECK(!(r.flags & CS370_FLAG_MISSING));
        CHECK(r.flags & CS370_FLAG_SUSPECT);
        CHECK(r.temp_c == 260);
    }
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* The miss streak that "dht miss n=<n>" logs resets on the next good
 * read: two separate single-sample outages log "dht miss n=1" twice,
 * never climbing to n=2, rather than accumulating across the good
 * reading in between. */
static void test_dht_miss_streak_resets(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-miss-reset");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    write_dht_device(iio_base, "19800\n", "46000\n");

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    CHECK(recv_timeout(fds[1], &r, 5000) == 1); /* seq0: good baseline */

    set_dht_channel(iio_base, "in_temp_input", NULL); /* miss #1 of streak A */
    if (recv_timeout(fds[1], &r, 5000) == 1)
        CHECK(r.flags & CS370_FLAG_MISSING);

    set_dht_channel(iio_base, "in_temp_input", "20000\n"); /* good again */
    if (recv_timeout(fds[1], &r, 5000) == 1)
        CHECK(!(r.flags & CS370_FLAG_MISSING));

    set_dht_channel(iio_base, "in_temp_input", NULL); /* miss #1 of streak B */
    if (recv_timeout(fds[1], &r, 5000) == 1)
        CHECK(r.flags & CS370_FLAG_MISSING);

    CHECK(log_count("dht miss n=1") == 2);
    CHECK(log_count("dht miss n=2") == 0);
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* After enough consecutive misses to cross CS370_DHT_MISS_FORGET, the
 * last-known reading is forgotten: a real change across the outage, big
 * enough to have tripped the rate-of-change SUSPECT check against the
 * old baseline, comes back plain instead -- the point of the review
 * finding this covers (main.c's have_last_dht across a MISSING gap).
 * The override keeps the outage at 2 misses instead of a real ~60 s one. */
static void test_dht_forgets_baseline_after_outage(void)
{
    int before = failures;
    char iio_base[300];
    int fds[2] = {-1, -1};
    struct cs370_record r;
    pid_t pid = -1;

    use_run_dir("dht-forget");
    snprintf(iio_base, sizeof(iio_base), "%s/iio", run_dir);
    write_dht_device(iio_base, "20000\n", "46000\n"); /* baseline: 20.0 degC */

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] < 0)
        goto out;
    setenv("CS370_FAKE_SENSORS", "0", 1);
    setenv("CS370_DHT_IIO_BASE", iio_base, 1);
    setenv("CS370_DHT_MISS_FORGET", "2", 1);
    pid = start_sensord("dht");
    CHECK(pid > 0);
    fds[1] = accept_timeout(fds[0], 3000);
    CHECK(fds[1] >= 0);
    if (pid <= 0 || fds[1] < 0)
        goto out;

    CHECK(recv_timeout(fds[1], &r, 5000) == 1); /* seq0: good baseline, 20.0 degC */

    set_dht_channel(iio_base, "in_temp_input", NULL);
    if (recv_timeout(fds[1], &r, 5000) == 1) /* miss #1 */
        CHECK(r.flags & CS370_FLAG_MISSING);
    if (recv_timeout(fds[1], &r, 5000) == 1) /* miss #2: hits CS370_DHT_MISS_FORGET */
        CHECK(r.flags & CS370_FLAG_MISSING);

    /* 30.0 degC: a 10 degC jump from the 20.0 degC baseline -- well over
     * the 5 degC step bound, but have_last_dht was just cleared, so
     * there is nothing to compare against. Still inside the absolute
     * bounds, so it must come back plain, not SUSPECT. */
    set_dht_channel(iio_base, "in_temp_input", "30000\n");
    if (recv_timeout(fds[1], &r, 5000) == 1) {
        CHECK(cs370_record_valid(&r));
        CHECK(!(r.flags & (CS370_FLAG_MISSING | CS370_FLAG_SUSPECT)));
        CHECK(r.temp_c == 300);
    }
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    unsetenv("CS370_DHT_IIO_BASE");
    unsetenv("CS370_DHT_MISS_FORGET");
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    remove_tree(iio_base);
    finish_run_dir(before);
}

/* With the hub down the whole time, drops pile up (light at 2 Hz gives
 * ~24 over 12 s) but the "hub lost, dropped=" line is debounced to at most
 * one per DROP_LOG_NS (10 s): one right after the first drop, not one per
 * drop. */
static void test_drop_log_debounce(void)
{
    int before = failures;
    int fds[2] = {-1, -1};
    pid_t pid = -1;

    use_run_dir("drop-debounce");
    pid = start_sensord("light");
    CHECK(pid > 0);
    if (pid <= 0)
        goto out;
    CHECK(wait_log("sensord light start hub=", 3000));

    sleep_ms(12000);
    CHECK(log_has("sensord light hub lost, dropped="));
    CHECK(log_count("sensord light hub lost, dropped=") <= 2);

    fds[0] = cs370_listen(hub_sock);
    CHECK(fds[0] >= 0);
    if (fds[0] >= 0)
        fds[1] = accept_timeout(fds[0], 10000);
    CHECK(fds[1] >= 0);
    CHECK(stop_sensord(pid) == 0);
    pid = -1;

out:
    if (pid > 0)
        stop_sensord(pid);
    if (fds[1] >= 0)
        close(fds[1]);
    if (fds[0] >= 0)
        close(fds[0]);
    finish_run_dir(before);
}

int main(void)
{
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }

    test_heartbeat_reports_rss();
    test_fake_light_valid_and_consecutive();
    test_fake_dht_valid_and_rate();
    test_hub_absent_then_appears();
    test_hub_restart();
    test_clean_exit_no_hub();
    test_bad_args();
    test_dht_real_no_device();
    test_light_real_no_device();
    test_dht_device_appears_later();
    test_dht_real_end_to_end();
    test_dht_suspect_absolute();
    test_dht_suspect_rate_of_change();
    test_dht_miss_streak_resets();
    test_dht_forgets_baseline_after_outage();
    test_drop_log_debounce();

    if (rmdir(base) != 0)
        perror("rmdir test dir");

    if (failures == 0)
        puts("test_sensord: ok");
    return failures ? 1 : 0;
}
