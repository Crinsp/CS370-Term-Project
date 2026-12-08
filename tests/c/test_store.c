/*
 * Integration test: runs the store binary as a child process and plays the
 * hub on store.sock. Each case gets its own run dir and data dir; the
 * store's stderr goes to store.log there and is printed if the case fails.
 * Tests send SIGUSR1 and read the heartbeat line instead of sleeping.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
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
#include <utime.h>

#include "ipc.h"
#include "record.h"
#include "seglog.h"

#ifndef STORE_BIN
#error "build with -DSTORE_BIN='\"path/to/store\"' (the Makefile does)"
#endif

static int failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                               \
        }                                                             \
    } while (0)

#define HDR ((off_t)sizeof(struct seglog_header))
#define REC ((off_t)sizeof(struct cs370_record))

static char base[] = "/tmp/cs370-test-store-XXXXXX";
static char case_dir[256], run_dir[300], data_dir[300];
static char store_sock[PATH_MAX], log_path[PATH_MAX];
static pid_t log_copier = -1; /* see start_store_limited() */

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

/* <base>/<name>/{run,data}; the data dir is shared by every start in a case. */
static void use_case_dir(const char *name)
{
    snprintf(case_dir, sizeof(case_dir), "%s/%s", base, name);
    snprintf(run_dir, sizeof(run_dir), "%s/run", case_dir);
    snprintf(data_dir, sizeof(data_dir), "%s/data", case_dir);
    if (mkdir(case_dir, 0700) != 0 || mkdir(run_dir, 0700) != 0)
        perror("mkdir case dir");
    setenv("CS370_RUN_DIR", run_dir, 1);
    setenv("CS370_DATA_DIR", data_dir, 1);
    snprintf(store_sock, sizeof(store_sock), "%s/%s", run_dir, CS370_STORE_SOCK);
    snprintf(log_path, sizeof(log_path), "%s/store.log", case_dir);
}

/* Removes every file in dir, then dir. */
static void remove_dir(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    char p[PATH_MAX];

    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        snprintf(p, sizeof(p), "%s/%s", dir, e->d_name);
        if (unlink(p) != 0)
            perror(p);
    }
    if (d)
        closedir(d);
    if (rmdir(dir) != 0 && errno != ENOENT)
        perror(dir);
}

static void finish_case(int failures_before)
{
    if (log_copier > 0) {
        waitpid(log_copier, NULL, 0);
        log_copier = -1;
    }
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
    remove_dir(run_dir);
    remove_dir(data_dir);
    if (rmdir(case_dir) != 0)
        perror("rmdir case dir");
}

/* Copies the pipe to store.log until EOF. Used when the store runs under
 * RLIMIT_FSIZE, which would otherwise cap its own log file too. */
static pid_t start_log_copier(int rd, int wr)
{
    pid_t pid = fork();

    if (pid == 0) {
        char buf[512];
        ssize_t n;
        int fd;

        close(wr); /* or the copier never sees EOF */
        fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0)
            _exit(127);
        while ((n = read(rd, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
            if (n > 0 && write(fd, buf, (size_t)n) != n)
                _exit(1);
        _exit(0);
    }
    if (pid < 0)
        perror("fork log copier");
    return pid;
}

/* Starts the store with its stderr appended to store.log. fsize_limit > 0
 * caps the files it may write (RLIMIT_FSIZE, SIGXFSZ ignored), which makes
 * its writes fail with EFBIG past that size; its stderr then goes through a
 * pipe and a copier process, which the limit does not reach. */
static pid_t start_store_limited(rlim_t fsize_limit)
{
    int p[2] = {-1, -1};
    pid_t pid, copier = -1;

    if (fsize_limit) {
        if (pipe(p) != 0) {
            perror("pipe");
            return -1;
        }
        copier = start_log_copier(p[0], p[1]);
    }
    pid = fork();
    if (pid == 0) {
        int fd = fsize_limit ? p[1] : open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        if (!fsize_limit)
            close(fd); /* now stderr; the store must not inherit a second copy */
        if (fsize_limit) {
            struct rlimit lim = {fsize_limit, RLIM_INFINITY};
            close(p[0]);
            close(p[1]);
            signal(SIGXFSZ, SIG_IGN);
            if (setrlimit(RLIMIT_FSIZE, &lim) != 0)
                _exit(127);
        }
        execl(STORE_BIN, "store", (char *)NULL);
        _exit(127);
    }
    if (pid < 0)
        perror("fork");
    if (fsize_limit) {
        /* Only the store holds the write end now: the copier sees EOF when
         * the store exits, and is reaped by finish_case(). */
        close(p[0]);
        close(p[1]);
        log_copier = copier;
    }
    return pid;
}

static pid_t start_store(void)
{
    return start_store_limited(0);
}

/* Exit status once the store exits on its own within ms, else -1 (and it is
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

static int stop_store(pid_t pid)
{
    if (pid <= 0)
        return -1;
    kill(pid, SIGTERM);
    return wait_exit(pid, 3000);
}

/* The store needs a moment to create store.sock. */
static int connect_store(void)
{
    for (int i = 0; i < 300; i++) {
        int fd = cs370_connect(store_sock);
        if (fd >= 0)
            return fd;
        sleep_ms(10);
    }
    return -1;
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

struct store_status {
    char hub[8];
    uint64_t appended, rejected, unstored;
    unsigned unsynced;
    char state[16];
};

/* Asks the store for a heartbeat (SIGUSR1) and parses the new line. */
static int store_status(pid_t pid, struct store_status *s)
{
    int before = log_count("store alive ");

    kill(pid, SIGUSR1);
    for (int i = 0; i < 100 && log_count("store alive ") <= before; i++)
        sleep_ms(10);
    if (log_count("store alive ") <= before)
        return -1;

    const char *p = read_log(), *last = NULL;
    while ((p = strstr(p, "store alive ")) != NULL)
        last = p++;
    return sscanf(last,
                  "store alive hub=%7s appended=%" SCNu64 " rejected=%" SCNu64
                  " unstored=%" SCNu64 " unsynced=%u state=%15s",
                  s->hub, &s->appended, &s->rejected, &s->unstored, &s->unsynced,
                  s->state) == 6 ? 0 : -1;
}

/* Waits up to 5 s for the counters to reach exactly these values. */
static int wait_counts(pid_t pid, uint64_t appended, uint64_t rejected, uint64_t unstored)
{
    struct store_status s;

    for (int i = 0; i < 100; i++) {
        if (store_status(pid, &s) == 0 && s.appended == appended &&
            s.rejected == rejected && s.unstored == unstored)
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

static off_t seg_size(const char *name)
{
    char p[PATH_MAX];
    struct stat st;

    snprintf(p, sizeof(p), "%s/%s", data_dir, name);
    return stat(p, &st) == 0 ? st.st_size : -1;
}

/* The segment holds a valid header for boot_id and exactly the records
 * from..to-1, in order, byte-identical. */
static void expect_segment(const char *name, uint64_t boot_id, uint32_t from, uint32_t to)
{
    char p[PATH_MAX];
    struct seglog_header h;
    struct cs370_record got;
    FILE *f;

    CHECK(seg_size(name) == HDR + (off_t)(to - from) * REC);
    snprintf(p, sizeof(p), "%s/%s", data_dir, name);
    f = fopen(p, "rb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK(fread(&h, sizeof(h), 1, f) == 1);
    CHECK(memcmp(h.magic, SEGLOG_MAGIC, 8) == 0 && h.boot_id == boot_id);
    CHECK(h.crc32 == crc32_of(&h, offsetof(struct seglog_header, crc32)));
    for (uint32_t s = from; s < to; s++) {
        struct cs370_record want = rec(s);
        int ok = fread(&got, sizeof(got), 1, f) == 1 && memcmp(&got, &want, sizeof(got)) == 0;
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "  expected seq %u\n", s);
            break;
        }
    }
    fclose(f);
}

/* Valid records are appended; bad CRC, bad source and wrong size are
 * rejected and never written; SIGTERM exits 0, unlinks store.sock and leaves
 * every record in the segment. */
static void test_append_and_reject(void)
{
    int before = failures;
    struct cs370_record bad;
    char junk[16] = {0};
    pid_t pid;
    int fd;

    use_case_dir("append");
    pid = start_store();
    CHECK(pid > 0);
    fd = connect_store();
    CHECK(fd >= 0);
    if (pid > 0 && fd >= 0) {
        send_range(fd, 0, 3);
        bad = rec(100);
        bad.crc32 ^= 1;
        CHECK(cs370_send_record(fd, &bad) == 0);
        bad = rec(101);
        bad.source = CS370_SOURCE_COUNT;
        cs370_record_seal(&bad);
        CHECK(cs370_send_record(fd, &bad) == 0);
        CHECK(send(fd, junk, sizeof(junk), MSG_NOSIGNAL) == (ssize_t)sizeof(junk));
        send_range(fd, 3, 5);
        CHECK(wait_counts(pid, 5, 3, 0));
        CHECK(log_has("reason=crc") && log_has("reason=source") && log_has("reason=size"));
    }
    CHECK(stop_store(pid) == 0);
    CHECK(access(store_sock, F_OK) != 0);
    expect_segment("seg-1-0.cs370", 1, 0, 5);
    CHECK(log_has("store exit status=0 appended=5 rejected=3 unstored=0"));
    if (fd >= 0)
        close(fd);
    finish_case(before);
}

/* The 48-hour soak needs memory in every heartbeat, not just event counts
 * (src/common/rss.h). store_status() already stops parsing before this
 * field (checked when it was added), so nothing catches it silently being
 * dropped without a dedicated check. */
static void test_heartbeat_reports_rss(void)
{
    int before = failures;
    pid_t pid;
    int fd;
    struct store_status s;

    use_case_dir("heartbeat-rss");
    pid = start_store();
    CHECK(pid > 0);
    /* connect_store() only returns once store.sock exists, which (like
     * every other test here relies on implicitly) cannot happen before
     * install_signals() -- sending SIGUSR1 any earlier risks the window
     * between execve() returning and the new image's own sigaction()
     * call, where SIGUSR1's default action (terminate) still applies. */
    fd = connect_store();
    CHECK(fd >= 0);
    if (pid > 0 && fd >= 0) {
        CHECK(store_status(pid, &s) == 0);
        CHECK(log_has(" rss_kb="));
    }
    if (fd >= 0)
        close(fd);
    CHECK(stop_store(pid) == 0);
    finish_case(before);
}

/* Records already in the socket when SIGTERM arrives are still appended. */
static void test_drain_on_sigterm(void)
{
    int before = failures;
    pid_t pid;
    int fd;

    use_case_dir("drain");
    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0)
        send_range(fd, 0, 50);
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 50);
    if (fd >= 0)
        close(fd);
    finish_case(before);
}

/* Each start takes a new boot_id and segment; earlier segments are kept. */
static void test_restart_new_segment(void)
{
    int before = failures;
    pid_t pid;
    int fd;

    use_case_dir("restart");
    for (uint32_t boot = 1; boot <= 2; boot++) {
        pid = start_store();
        fd = connect_store();
        CHECK(pid > 0 && fd >= 0);
        if (fd >= 0) {
            send_range(fd, boot * 10, boot * 10 + 3);
            CHECK(wait_counts(pid, 3, 0, 0));
            close(fd);
        }
        CHECK(stop_store(pid) == 0);
    }
    expect_segment("seg-1-0.cs370", 1, 10, 13);
    expect_segment("seg-2-0.cs370", 2, 20, 23);
    finish_case(before);
}

/* A second hub connection replaces the first after its records are taken. */
static void test_hub_replaced(void)
{
    int before = failures;
    struct store_status s;
    pid_t pid;
    int a, b = -1;

    use_case_dir("replace");
    pid = start_store();
    a = connect_store();
    CHECK(pid > 0 && a >= 0);
    if (a >= 0) {
        send_range(a, 0, 3);
        b = connect_store();
        CHECK(b >= 0);
    }
    if (b >= 0) {
        send_range(b, 3, 6);
        CHECK(wait_counts(pid, 6, 0, 0));
        CHECK(store_status(pid, &s) == 0 && strcmp(s.hub, "up") == 0);
        CHECK(log_has("store hub replaced"));
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 6);
    if (a >= 0)
        close(a);
    if (b >= 0)
        close(b);
    finish_case(before);
}

/* A record below the 13-record batch is fdatasync'ed within 5 s. */
static void test_sync_timer(void)
{
    int before = failures;
    struct store_status s;
    int synced = 0;
    pid_t pid;
    int fd;

    use_case_dir("timer");
    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 1);
        CHECK(wait_counts(pid, 1, 0, 0));
        CHECK(store_status(pid, &s) == 0 && s.unsynced == 1);
        for (int i = 0; i < 70 && !synced; i++) { /* up to 7 s */
            sleep_ms(100);
            synced = store_status(pid, &s) == 0 && s.unsynced == 0;
        }
        CHECK(synced);
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    finish_case(before);
}

/* A write failure stops appending but not the store: it keeps reading the
 * hub, counts what it could not store, reports it in the heartbeat and
 * still exits 0. EFBIG stands in for ENOSPC here (no unprivileged way to fill
 * a disk); test_seglog covers ENOSPC itself with /dev/full. */
static void test_write_failure_keeps_running(void)
{
    int before = failures;
    struct store_status s;
    pid_t pid;
    int fd;

    use_case_dir("full");
    pid = start_store_limited((rlim_t)(HDR + 2 * REC));
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 5);
        CHECK(wait_counts(pid, 2, 0, 3));
        CHECK(store_status(pid, &s) == 0 && strcmp(s.state, "failed") == 0 &&
              strcmp(s.hub, "up") == 0);
        CHECK(log_count("store write error") == 1); /* logged once, not per record */
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 2);
    finish_case(before);
}

/* A data dir that cannot be used is a startup failure: exit 1, no socket. */
static void test_startup_failure(void)
{
    int before = failures;
    pid_t pid;
    FILE *f;

    use_case_dir("badstart");
    f = fopen(data_dir, "w"); /* a file where the directory should be */
    CHECK(f != NULL);
    if (f)
        fclose(f);
    pid = start_store();
    CHECK(pid > 0);
    if (pid > 0)
        CHECK(wait_exit(pid, 3000) == 1);
    CHECK(access(store_sock, F_OK) != 0);
    CHECK(log_has("store exit status=1"));
    unlink(data_dir);
    finish_case(before);
}

/* A torn tail left by a crash (simulated here by truncating the clean
 * segment mid-record, as a power cut would leave it) is repaired on the
 * next start through the real startup path: the old segment is cut back to
 * its last whole, CRC-valid record, and the new boot's own segment is
 * unaffected. */
static void test_recover_on_restart(void)
{
    int before = failures;
    pid_t pid;
    int fd;
    char p[PATH_MAX];

    use_case_dir("recover");
    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 5);
        CHECK(wait_counts(pid, 5, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 5);

    snprintf(p, sizeof(p), "%s/seg-1-0.cs370", data_dir);
    CHECK(truncate(p, HDR + 4 * REC + 10) == 0); /* chop the 5th record's tail */

    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 50, 52);
        CHECK(wait_counts(pid, 2, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("store recover truncated"));
    expect_segment("seg-1-0.cs370", 1, 0, 4);   /* the torn 5th record is gone */
    expect_segment("seg-2-0.cs370", 2, 50, 52); /* the new boot is unaffected */
    finish_case(before);
}

/* The very first boot (boot_id becomes 1) never calls recovery at all: a
 * stray seg-0-0.cs370 placed in the data dir beforehand (as if a boot 0 had
 * existed) is left completely alone, proving the boot_id > 1 guard in
 * store_open_log(), not just that there happens to be nothing to recover. */
static void test_recover_first_boot_skipped(void)
{
    int before = failures;
    struct seglog_header h;
    unsigned char buf[(size_t)HDR + 10];
    char p[PATH_MAX];
    pid_t pid;
    FILE *f;
    int fd;

    use_case_dir("recover-first");
    CHECK(mkdir(data_dir, 0700) == 0);

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, SEGLOG_MAGIC, sizeof(h.magic));
    h.version = SEGLOG_VERSION;
    h.crc32 = crc32_of(&h, offsetof(struct seglog_header, crc32));
    memcpy(buf, &h, sizeof(h));
    memset(buf + sizeof(h), 0xAA, sizeof(buf) - sizeof(h)); /* a torn tail */

    snprintf(p, sizeof(p), "%s/seg-0-0.cs370", data_dir);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) {
        CHECK(fwrite(buf, 1, sizeof(buf), f) == sizeof(buf));
        fclose(f);
    }

    pid = start_store();
    fd = connect_store(); /* waits for store.sock, so SIGTERM below is not racing execve */
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0)
        close(fd);
    CHECK(stop_store(pid) == 0);

    /* Not "recover": the data dir path itself is ".../recover-first/data". */
    CHECK(!log_has("store recover") && !log_has("store: recover"));
    CHECK(seg_size("seg-0-0.cs370") == (off_t)sizeof(buf)); /* untouched */
    expect_segment("seg-1-0.cs370", 1, 0, 0);
    finish_case(before);
}

/* A gap in the boot_id sequence (the next boot bumped the counter but never
 * created its segment, e.g. it hit ENOSPC right there or was killed first)
 * must not strand the real previous segment, two boots back: recovery
 * walks backward past the missing one to find and repair it. */
static void test_recover_boot_id_gap(void)
{
    int before = failures;
    off_t torn;
    char p[PATH_MAX];
    pid_t pid;
    int fd;
    FILE *f;

    use_case_dir("recover-gap");
    pid = start_store(); /* boot 1 */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 5);
        CHECK(wait_counts(pid, 5, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 5);

    snprintf(p, sizeof(p), "%s/seg-1-0.cs370", data_dir);
    torn = HDR + 4 * REC + 10;
    CHECK(truncate(p, torn) == 0); /* boot 1's own torn tail */

    snprintf(p, sizeof(p), "%s/boot_id", data_dir);
    f = fopen(p, "w"); /* boot 2: counter bumped, segment never created */
    CHECK(f != NULL);
    if (f) {
        CHECK(fputs("2\n", f) >= 0);
        fclose(f);
    }

    pid = start_store(); /* boot 3: boot 2 left nothing, so recovery steps back to boot 1 */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 30, 32);
        CHECK(wait_counts(pid, 2, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("store recover truncated"));
    expect_segment("seg-1-0.cs370", 1, 0, 4); /* the gap didn't strand it: repaired */
    expect_segment("seg-3-0.cs370", 3, 30, 32);
    finish_case(before);
}

/* Combines the two: a boot that rotated (so it has more than one segment)
 * is the one a later boot_id gap steps back to. Recovery must repair the
 * *last* of that boot's segments (highest_index(), not index 0), proving
 * the gap search and the rotation-aware index search compose correctly. */
static void test_recover_boot_id_gap_after_rotation(void)
{
    int before = failures;
    off_t torn;
    char p[PATH_MAX];
    pid_t pid;
    int fd;
    FILE *f;

    use_case_dir("recover-gap-rotate");
    snprintf(p, sizeof(p), "%jd", (intmax_t)(HDR + 3 * REC));
    setenv("CS370_SEGLOG_MAX_BYTES", p, 1);

    pid = start_store(); /* boot 1: rotates once, mid-boot */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 5); /* 0,1,2 -> seg-1-0 (hits the limit, rotates); 3,4 -> seg-1-1 */
        CHECK(wait_counts(pid, 5, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 3);
    expect_segment("seg-1-1.cs370", 1, 3, 5);

    snprintf(p, sizeof(p), "%s/seg-1-1.cs370", data_dir);
    torn = HDR + 1 * REC + 10; /* seg-1-1's own tail torn, not seg-1-0's */
    CHECK(truncate(p, torn) == 0);

    snprintf(p, sizeof(p), "%s/boot_id", data_dir);
    f = fopen(p, "w"); /* boot 2: counter bumped, segment never created */
    CHECK(f != NULL);
    if (f) {
        CHECK(fputs("2\n", f) >= 0);
        fclose(f);
    }

    pid = start_store(); /* boot 3: steps back to boot 1, repairs its last segment */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 50, 52);
        CHECK(wait_counts(pid, 2, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("store recover truncated"));
    expect_segment("seg-1-0.cs370", 1, 0, 3);  /* untouched: it was never the tail */
    expect_segment("seg-1-1.cs370", 1, 3, 4);  /* repaired: its own torn tail cut */
    expect_segment("seg-3-0.cs370", 3, 50, 52);

    unsetenv("CS370_SEGLOG_MAX_BYTES");
    finish_case(before);
}

/* CS370_SEGLOG_MAX_BYTES lets a test force rotation without writing 8 MiB:
 * once the segment reaches it, the next good record goes into a new,
 * higher-index segment under the same boot, mid-boot, with no restart. */
static void test_rotation_via_store(void)
{
    int before = failures;
    char buf[32];
    pid_t pid;
    int fd;

    use_case_dir("rotate");
    snprintf(buf, sizeof(buf), "%jd", (intmax_t)(HDR + 2 * REC));
    setenv("CS370_SEGLOG_MAX_BYTES", buf, 1);

    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 5);
        CHECK(wait_counts(pid, 5, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    /* The limit is per-segment, so it keeps firing: 2 records each until
     * the last one, which has only as many as are left to send. */
    expect_segment("seg-1-0.cs370", 1, 0, 2);
    expect_segment("seg-1-1.cs370", 1, 2, 4);
    expect_segment("seg-1-2.cs370", 1, 4, 5);

    unsetenv("CS370_SEGLOG_MAX_BYTES");
    finish_case(before);
}

/* CS370_RETENTION_DAYS lets a test force deletion without waiting 14 real
 * days: backdating a closed segment's mtime past a small override deletes
 * it on the next start, through the real startup path, and never touches
 * the segment the new boot is actively writing to. */
static void test_retention_via_store(void)
{
    int before = failures;
    char p[PATH_MAX];
    struct utimbuf tb;
    pid_t pid;
    int fd;

    use_case_dir("retain");
    setenv("CS370_RETENTION_DAYS", "1", 1);

    pid = start_store(); /* boot 1 */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 3);
        CHECK(wait_counts(pid, 3, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);
    expect_segment("seg-1-0.cs370", 1, 0, 3);

    snprintf(p, sizeof(p), "%s/seg-1-0.cs370", data_dir);
    tb.actime = tb.modtime = time(NULL) - 2 * 24 * 3600; /* 2 days: past the 1-day limit */
    CHECK(utime(p, &tb) == 0);

    pid = start_store(); /* boot 2: deletes boot 1's now-old segment on the way up */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 50, 52);
        CHECK(wait_counts(pid, 2, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("store retention deleted seg-1-0.cs370"));
    CHECK(seg_size("seg-1-0.cs370") == -1);
    expect_segment("seg-2-0.cs370", 2, 50, 52); /* the active segment is never swept */
    unsetenv("CS370_RETENTION_DAYS");
    finish_case(before);
}

/* CS370_SEGLOG_MAX_BYTES above off_t's range would otherwise wrap negative,
 * making seglog_should_rotate() true for every size: the override is
 * rejected and logged instead, falling back to the 8 MiB default. */
static void test_rotation_bytes_override_rejects_huge(void)
{
    int before = failures;
    pid_t pid;
    int fd;

    use_case_dir("rotate-huge");
    setenv("CS370_SEGLOG_MAX_BYTES", "9223372036854775808" /* INT64_MAX + 1 */, 1);

    pid = start_store();
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 3);
        CHECK(wait_counts(pid, 3, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("CS370_SEGLOG_MAX_BYTES=9223372036854775808 is not a number"));
    expect_segment("seg-1-0.cs370", 1, 0, 3); /* no rotation: fell back to the default */

    unsetenv("CS370_SEGLOG_MAX_BYTES");
    finish_case(before);
}

/* CS370_RETENTION_DAYS large enough that days * 86400 would wrap uint64_t
 * could come out tiny, deleting everything: the override is rejected and
 * logged instead, falling back to the 14-day default. */
static void test_retention_days_override_rejects_huge(void)
{
    int before = failures;
    char p[PATH_MAX];
    struct utimbuf tb;
    pid_t pid;
    int fd;

    use_case_dir("retain-huge");
    setenv("CS370_RETENTION_DAYS", "99999999999999999" /* > UINT64_MAX / 86400 */, 1);

    pid = start_store(); /* boot 1 */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 0, 2);
        CHECK(wait_counts(pid, 2, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    snprintf(p, sizeof(p), "%s/seg-1-0.cs370", data_dir);
    tb.actime = tb.modtime = time(NULL) - 2 * 24 * 3600; /* 2 days: well within 14 */
    CHECK(utime(p, &tb) == 0);

    pid = start_store(); /* boot 2: would delete everything if the override had wrapped tiny */
    fd = connect_store();
    CHECK(pid > 0 && fd >= 0);
    if (fd >= 0) {
        send_range(fd, 50, 51);
        CHECK(wait_counts(pid, 1, 0, 0));
        close(fd);
    }
    CHECK(stop_store(pid) == 0);

    CHECK(log_has("CS370_RETENTION_DAYS=99999999999999999 is not a number"));
    CHECK(!log_has("store retention deleted")); /* fell back to 14 days, not near-zero */
    expect_segment("seg-1-0.cs370", 1, 0, 2); /* survived: the bad override never took effect */

    unsetenv("CS370_RETENTION_DAYS");
    finish_case(before);
}

int main(void)
{
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }

    test_heartbeat_reports_rss();
    test_append_and_reject();
    test_drain_on_sigterm();
    test_restart_new_segment();
    test_hub_replaced();
    test_sync_timer();
    test_write_failure_keeps_running();
    test_startup_failure();
    test_recover_on_restart();
    test_recover_first_boot_skipped();
    test_recover_boot_id_gap();
    test_recover_boot_id_gap_after_rotation();
    test_rotation_via_store();
    test_retention_via_store();
    test_rotation_bytes_override_rejects_huge();
    test_retention_days_override_rejects_huge();

    if (rmdir(base) != 0)
        perror("rmdir test dir");
    if (failures == 0)
        puts("test_store: ok");
    return failures ? 1 : 0;
}
