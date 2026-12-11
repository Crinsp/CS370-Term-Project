/*
 * Integration test: runs the rollup binary as a child process against
 * segment files the test writes by hand, and checks the day files, the
 * cursor and the heartbeat it produces. Each case gets its own data dir;
 * rollup's stderr goes to rollup.log there and is printed if the case
 * fails. The daemon is run with a 50 ms scan interval so cases don't wait.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "record.h"
#include "rollup.h"
#include "seglog.h"

#ifndef ROLLUP_BIN
#error "build with -DROLLUP_BIN='\"path/to/rollup\"' (the Makefile does)"
#endif

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

#define T0  1767225600u /* 2026-01-01 00:00:00 UTC; a multiple of 60 */
#define DAY "roll-20260101.cs370r"

static char base[] = "/tmp/cs370-test-rollup-daemon-XXXXXX";
static char case_dir[256], data_dir[300], out_dir[320], log_path[PATH_MAX];

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static void use_case_dir(const char *name, const char *idle_s)
{
    snprintf(case_dir, sizeof(case_dir), "%s/%s", base, name);
    snprintf(data_dir, sizeof(data_dir), "%s/data", case_dir);
    snprintf(out_dir, sizeof(out_dir), "%s/rollup", data_dir);
    snprintf(log_path, sizeof(log_path), "%s/rollup.log", case_dir);
    if (mkdir(case_dir, 0700) != 0 || mkdir(data_dir, 0700) != 0)
        perror("mkdir case dir");
    setenv("CS370_DATA_DIR", data_dir, 1);
    setenv("CS370_ROLLUP_SCAN_MS", "50", 1);
    setenv("CS370_ROLLUP_IDLE_S", idle_s, 1);
    unsetenv("CS370_ROLLUP_DAYS");
    unsetenv("CS370_ROLLUP_MAX_BYTES");
}

static void make_out_dir(void)
{
    if (mkdir(out_dir, 0700) != 0 && errno != EEXIST)
        perror("mkdir rollup dir");
}

static void finish_case(int failures_before)
{
    char cmd[PATH_MAX + 16];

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
    snprintf(cmd, sizeof(cmd), "rm -rf %s", case_dir);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", case_dir);
}

static int log_count(const char *needle);

/* Starts the daemon and returns once it has printed its start-up heartbeat,
 * which comes after its signal handlers are installed: a SIGUSR1 sent any
 * earlier would hit the default action and kill it. */
static pid_t start_rollup(void)
{
    int before = log_count("rollup alive ");
    pid_t pid = fork();

    if (pid == 0) {
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        close(fd);
        execl(ROLLUP_BIN, "rollup", (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        perror("fork");
        return pid;
    }
    for (int i = 0; i < 500 && log_count("rollup alive ") <= before; i++)
        sleep_ms(10);
    CHECK(log_count("rollup alive ") > before);
    return pid;
}

/* Exit status once the child exits within ms, else -1 (and it is killed). */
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

static int stop_rollup(pid_t pid)
{
    if (pid <= 0)
        return -1;
    kill(pid, SIGTERM);
    return wait_exit(pid, 3000);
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

struct status {
    uint64_t records, rows, rejected, unclocked, gaps;
    char state[16];
};

/* Asks for a heartbeat (SIGUSR1) and parses the new line. */
static int get_status(pid_t pid, struct status *s)
{
    int before = log_count("rollup alive ");
    const char *p, *last = NULL;

    kill(pid, SIGUSR1);
    for (int i = 0; i < 100 && log_count("rollup alive ") <= before; i++)
        sleep_ms(10);
    if (log_count("rollup alive ") <= before)
        return -1;
    p = read_log();
    while ((p = strstr(p, "rollup alive ")) != NULL)
        last = p++;
    return sscanf(last,
                  "rollup alive records=%" SCNu64 " rows=%" SCNu64 " rejected=%" SCNu64
                  " unclocked=%" SCNu64 " gaps=%" SCNu64 " state=%15s",
                  &s->records, &s->rows, &s->rejected, &s->unclocked, &s->gaps, s->state) == 6
               ? 0 : -1;
}

/* Waits up to 5 s for the heartbeat to report at least these counters. */
static int wait_status(pid_t pid, uint64_t records, uint64_t rows)
{
    struct status s;

    for (int i = 0; i < 100; i++) {
        if (get_status(pid, &s) == 0 && s.records >= records && s.rows >= rows)
            return 1;
        sleep_ms(50);
    }
    return 0;
}

/* Entries in a /proc/<pid>/fd directory (the listing's own fd not counted
 * by the caller; see open_fds_self). -1 if it cannot be read. */
static int count_dir(const char *path)
{
    DIR *d = opendir(path);
    int n = 0;

    if (!d)
        return -1;
    for (struct dirent *e; (e = readdir(d)) != NULL;)
        if (e->d_name[0] != '.')
            n++;
    closedir(d);
    return n;
}

/* This process's own open fds, not counting the one count_dir() opens. */
static int open_fds_self(void)
{
    int n = count_dir("/proc/self/fd");

    return n < 0 ? -1 : n - 1;
}

/* ---- building segments and records ------------------------------------ */

static struct cs370_record dht(uint32_t wall_s, int rh_x10, int temp_x10, uint8_t flags)
{
    struct cs370_record r;

    memset(&r, 0, sizeof(r));
    r.wall_s = wall_s;
    r.source = CS370_SOURCE_DHT;
    r.flags = flags;
    if (!(flags & CS370_FLAG_MISSING)) {
        r.rh = (uint16_t)rh_x10;
        r.temp_c = (int16_t)temp_x10;
    }
    cs370_record_seal(&r);
    return r;
}

static struct cs370_record light(uint32_t wall_s, float lux, uint8_t flags)
{
    struct cs370_record r;

    memset(&r, 0, sizeof(r));
    r.wall_s = wall_s;
    r.source = CS370_SOURCE_LIGHT;
    r.flags = flags;
    r.lux = lux;
    cs370_record_seal(&r);
    return r;
}

static void seg_path(char *buf, size_t len, uint64_t boot, uint32_t index)
{
    snprintf(buf, len, "%s/seg-%" PRIu64 "-%" PRIu32 ".cs370", data_dir, boot, index);
}

/* Creates a segment with a valid header and the records (may be none). */
static void make_segment(uint64_t boot, uint32_t index, const struct cs370_record *recs, size_t n)
{
    char p[PATH_MAX];
    struct seglog_header h;
    FILE *f;

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, SEGLOG_MAGIC, sizeof(h.magic));
    h.boot_id = boot;
    h.boot_wall_s = T0;
    h.version = SEGLOG_VERSION;
    h.crc32 = crc32_of(&h, offsetof(struct seglog_header, crc32));
    seg_path(p, sizeof(p), boot, index);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK(fwrite(&h, sizeof(h), 1, f) == 1);
    if (n)
        CHECK(fwrite(recs, sizeof(*recs), n, f) == n);
    CHECK(fclose(f) == 0);
}

static void append_records(uint64_t boot, uint32_t index, const struct cs370_record *recs, size_t n)
{
    char p[PATH_MAX];
    int fd;

    seg_path(p, sizeof(p), boot, index);
    fd = open(p, O_WRONLY | O_APPEND);
    CHECK(fd >= 0);
    if (fd >= 0) {
        CHECK(write(fd, recs, n * sizeof(*recs)) == (ssize_t)(n * sizeof(*recs)));
        close(fd);
    }
}

static void write_text(const char *dir, const char *name, const char *text)
{
    char p[PATH_MAX];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s", dir, name);
    f = fopen(p, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

/* A file of exactly `size` zero bytes. */
static void write_sized(const char *dir, const char *name, off_t size)
{
    char p[PATH_MAX];

    write_text(dir, name, "");
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    CHECK(truncate(p, size) == 0);
}

static int exists_in(const char *dir, const char *name)
{
    char p[PATH_MAX];
    struct stat st;

    snprintf(p, sizeof(p), "%s/%s", dir, name);
    return stat(p, &st) == 0;
}

/* The cursor file's text, or "" if there is none. */
static const char *cursor_text(void)
{
    static char buf[64];
    char p[PATH_MAX];
    FILE *f;
    size_t n = 0;

    snprintf(p, sizeof(p), "%s/cursor", out_dir);
    f = fopen(p, "r");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    return buf;
}

/* Reads the rows in a day file into rows[]; every one must be valid. */
static size_t read_rows(const char *name, struct rollup_row *rows, size_t max)
{
    char p[PATH_MAX];
    FILE *f;
    size_t n = 0;

    snprintf(p, sizeof(p), "%s/%s", out_dir, name);
    f = fopen(p, "rb");
    if (!f)
        return 0;
    while (n < max && fread(&rows[n], sizeof(rows[n]), 1, f) == 1) {
        CHECK(rollup_row_valid(&rows[n]));
        n++;
    }
    fclose(f);
    return n;
}

/* Waits up to 5 s for at least `want` rows; returns how many there are. */
static size_t wait_rows(const char *name, size_t want)
{
    struct rollup_row rows[64];
    size_t n = 0;

    for (int i = 0; i < 250; i++) {
        n = read_rows(name, rows, 64);
        if (n >= want)
            return n;
        sleep_ms(20);
    }
    return n;
}

static int near(float a, float b)
{
    return fabsf(a - b) < 1e-3f;
}

static void day_name(char *buf, size_t len, time_t t)
{
    struct tm tm;

    gmtime_r(&t, &tm);
    snprintf(buf, len, "roll-%04d%02d%02d.cs370r", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

/* ---- cases ------------------------------------------------------------- */

static void case_start_stop(void)
{
    int before = failures;
    int self_fds = open_fds_self();
    pid_t pid;
    struct status s;
    char path[64];

    use_case_dir("start_stop", "1");
    pid = start_rollup();
    CHECK(pid > 0);
    for (int i = 0; i < 100 && !log_has("rollup alive "); i++)
        sleep_ms(10);
    CHECK(log_has("rollup start data="));
    CHECK(log_has("rollup alive ")); /* a heartbeat at start, well inside CLAUDE.md's 60 s */
    CHECK(log_has(" rss_kb=")); /* 48h soak: memory in every heartbeat, not just counts */
    CHECK(get_status(pid, &s) == 0 && s.records == 0 && s.rows == 0 && strcmp(s.state, "ok") == 0);
    CHECK(exists_in(data_dir, "rollup"));

    /* Everything the test process had open, plus the signal pipe: no leaked file. */
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    CHECK(self_fds >= 0 && count_dir(path) <= self_fds + 2);

    CHECK(stop_rollup(pid) == 0);
    CHECK(log_has("rollup exit status=0"));

    pid = start_rollup(); /* and again, ended by SIGINT this time */
    CHECK(get_status(pid, &s) == 0);
    kill(pid, SIGINT);
    CHECK(wait_exit(pid, 3000) == 0);
    finish_case(before);
}

static void case_rows_and_restart(void)
{
    int before = failures;
    int self_fds = open_fds_self();
    struct cs370_record recs[] = {
        dht(T0 + 1, 400, 200, 0),
        light(T0 + 2, 10.0f, CS370_FLAG_FAKE),
        light(T0 + 3, 30.0f, CS370_FLAG_FAKE),
        dht(T0 + 31, 500, 220, 0),
        dht(T0 + 41, 990, 990, CS370_FLAG_SUSPECT),
        dht(T0 + 51, 0, 0, CS370_FLAG_MISSING),
        light(T0 + 61, 5.0f, 0),
    };
    struct rollup_row rows[16];
    struct status s;
    char path[64];
    pid_t pid;

    use_case_dir("rows_and_restart", "1");
    make_segment(1, 0, recs, 7);
    pid = start_rollup();
    CHECK(wait_rows(DAY, 4) == 4);
    CHECK(read_rows(DAY, rows, 16) == 4);

    /* Minute T0: rh, temp, lux (in that order), then minute T0+60: lux. */
    CHECK(rows[0].minute_s == T0 && rows[0].metric == ROLLUP_RH);
    CHECK(rows[0].n_total == 4 && rows[0].n_used == 2 && rows[0].n_suspect == 1 &&
          rows[0].n_missing == 1 && rows[0].n_fake == 0);
    CHECK(near(rows[0].min, 40.0f) && near(rows[0].max, 50.0f) && near(rows[0].mean, 45.0f));
    CHECK(rows[1].minute_s == T0 && rows[1].metric == ROLLUP_TEMP && near(rows[1].mean, 21.0f));
    CHECK(rows[2].minute_s == T0 && rows[2].metric == ROLLUP_LUX);
    CHECK(rows[2].n_total == 2 && rows[2].n_fake == 2 && near(rows[2].mean, 20.0f));
    CHECK(rows[3].minute_s == T0 + 60 && rows[3].metric == ROLLUP_LUX);
    CHECK(rows[3].n_total == 1 && rows[3].n_fake == 0 && near(rows[3].mean, 5.0f));

    CHECK(get_status(pid, &s) == 0);
    CHECK(s.records == 7 && s.rows == 4 && s.rejected == 0 && s.unclocked == 0);

    /* The files it read and wrote are closed again. */
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    CHECK(self_fds >= 0 && count_dir(path) <= self_fds + 2);

    /* All 7 records consumed and no minute open: the cursor is the end. */
    CHECK(stop_rollup(pid) == 0);
    CHECK(strcmp(cursor_text(), "1 0 256\n") == 0);

    /* Restart: the cursor is past everything, so nothing is written twice. */
    pid = start_rollup();
    CHECK(get_status(pid, &s) == 0);
    sleep_ms(400);
    CHECK(get_status(pid, &s) == 0 && s.records == 0 && s.rows == 0);
    CHECK(read_rows(DAY, rows, 16) == 4);
    CHECK(stop_rollup(pid) == 0);
    CHECK(strcmp(cursor_text(), "1 0 256\n") == 0);
    finish_case(before);
}

static void case_open_minute_survives_restart(void)
{
    int before = failures;
    struct cs370_record first[] = {
        light(T0 + 1, 10.0f, 0), light(T0 + 2, 20.0f, 0), light(T0 + 3, 30.0f, 0),
    };
    struct cs370_record more[] = {
        light(T0 + 4, 40.0f, 0), light(T0 + 5, 50.0f, 0), light(T0 + 61, 60.0f, 0),
    };
    struct rollup_row rows[16];
    pid_t pid;

    use_case_dir("open_minute", "3600"); /* no idle flush: the minute stays open */
    make_segment(1, 0, first, 3);
    pid = start_rollup();
    CHECK(wait_status(pid, 3, 0));
    CHECK(read_rows(DAY, rows, 16) == 0); /* nothing is written for an open minute */
    CHECK(stop_rollup(pid) == 0);
    /* A stop does not flush it; the cursor points at its first record. */
    CHECK(read_rows(DAY, rows, 16) == 0);
    CHECK(strcmp(cursor_text(), "1 0 32\n") == 0);

    append_records(1, 0, more, 3);
    pid = start_rollup();
    CHECK(wait_rows(DAY, 1) == 1); /* minute T0 closes when the T0+60 record arrives */
    CHECK(read_rows(DAY, rows, 16) == 1);
    /* All five records of the minute, including the three read before the stop. */
    CHECK(rows[0].minute_s == T0 && rows[0].metric == ROLLUP_LUX && rows[0].n_total == 5);
    CHECK(near(rows[0].min, 10.0f) && near(rows[0].max, 50.0f) && near(rows[0].mean, 30.0f));
    CHECK(stop_rollup(pid) == 0);
    CHECK(strcmp(cursor_text(), "1 0 192\n") == 0); /* the T0+60 record, now the open minute */
    finish_case(before);
}

static void case_live_append_and_rotation(void)
{
    int before = failures;
    struct cs370_record a[] = {light(T0 + 1, 1.0f, 0), light(T0 + 2, 3.0f, 0)};
    struct cs370_record b[] = {light(T0 + 61, 7.0f, 0)};
    struct cs370_record c[] = {light(T0 + 121, 9.0f, 0)};
    struct rollup_row rows[16];
    pid_t pid;

    use_case_dir("live_rotation", "1");
    make_segment(1, 0, NULL, 0); /* header only */
    pid = start_rollup();
    sleep_ms(200);
    append_records(1, 0, a, 2);
    CHECK(wait_rows(DAY, 1) == 1);
    make_segment(1, 1, b, 1); /* rotation: a new segment appears */
    append_records(1, 1, c, 1);
    CHECK(wait_rows(DAY, 3) == 3);
    CHECK(read_rows(DAY, rows, 16) == 3);
    CHECK(rows[0].minute_s == T0 && rows[0].n_total == 2 && near(rows[0].mean, 2.0f));
    CHECK(rows[1].minute_s == T0 + 60 && near(rows[1].mean, 7.0f));
    CHECK(rows[2].minute_s == T0 + 120 && near(rows[2].mean, 9.0f));
    CHECK(stop_rollup(pid) == 0);
    CHECK(strcmp(cursor_text(), "1 1 96\n") == 0);
    finish_case(before);
}

static void case_minute_across_segments(void)
{
    /* A minute that straddles two segments keeps its first record as the cursor. */
    int before = failures;
    struct cs370_record a[] = {light(T0 + 1, 10.0f, 0)};
    struct cs370_record b[] = {light(T0 + 2, 30.0f, 0)};
    struct rollup_row rows[16];
    pid_t pid;

    use_case_dir("across_segments", "3600");
    make_segment(1, 0, a, 1);
    make_segment(1, 1, b, 1);
    pid = start_rollup();
    CHECK(wait_status(pid, 2, 0));
    CHECK(stop_rollup(pid) == 0);
    CHECK(strcmp(cursor_text(), "1 0 32\n") == 0);
    CHECK(read_rows(DAY, rows, 16) == 0);
    finish_case(before);
}

static void case_invalid_and_unclocked(void)
{
    int before = failures;
    struct cs370_record recs[4];
    struct rollup_row rows[16];
    struct status s;
    pid_t pid;

    recs[0] = light(T0 + 1, 8.0f, 0);
    recs[1] = light(T0 + 2, 9.0f, 0);
    recs[1].crc32 ^= 1; /* bad CRC */
    recs[2] = light(T0 + 3, 9.0f, 0);
    recs[2].source = 5; /* unknown source, re-sealed so only validity fails */
    recs[2].crc32 = crc32_of(&recs[2], offsetof(struct cs370_record, crc32));
    recs[3] = light(100, 4.0f, 0); /* stamped 1970: the clock was not set */

    use_case_dir("invalid", "1");
    make_segment(1, 0, recs, 4);
    pid = start_rollup();
    CHECK(wait_rows(DAY, 1) == 1);
    CHECK(read_rows(DAY, rows, 16) == 1);
    CHECK(rows[0].n_total == 1 && near(rows[0].mean, 8.0f));
    CHECK(get_status(pid, &s) == 0);
    CHECK(s.records == 1 && s.rejected == 2 && s.unclocked == 1);
    CHECK(log_has("rollup rejected invalid record at seg-1-0.cs370 offset 64"));
    CHECK(!exists_in(out_dir, "roll-19700101.cs370r"));
    CHECK(stop_rollup(pid) == 0);
    finish_case(before);
}

static void case_segment_gone_and_bad_cursor(void)
{
    static const char *bad[] = {"garbage\n", "1 0 33\n", ""};
    int before = failures;
    struct cs370_record r[] = {light(T0 + 1, 6.0f, 0)};
    struct rollup_row rows[16];
    struct status s;
    pid_t pid;

    /* The cursor names a segment that retention already removed. */
    use_case_dir("gap", "1");
    make_out_dir();
    write_text(out_dir, "cursor", "1 0 32\n");
    make_segment(2, 0, r, 1);
    pid = start_rollup();
    CHECK(wait_rows(DAY, 1) == 1);
    CHECK(log_has("rollup gap: seg-1-0.cs370 is gone"));
    CHECK(get_status(pid, &s) == 0 && s.gaps == 1 && s.records == 1);
    CHECK(read_rows(DAY, rows, 16) == 1 && near(rows[0].mean, 6.0f));
    CHECK(stop_rollup(pid) == 0);
    finish_case(before);

    /* A cursor that is not a cursor, one with a misaligned offset, an empty one. */
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        before = failures;
        use_case_dir("bad_cursor", "1");
        make_out_dir();
        write_text(out_dir, "cursor", bad[i]);
        make_segment(1, 0, r, 1);
        pid = start_rollup();
        CHECK(wait_rows(DAY, 1) == 1);
        CHECK(log_has("rollup: cursor unusable, starting from the oldest segment"));
        CHECK(stop_rollup(pid) == 0); /* does not crash-loop or exit 1 */
        CHECK(strcmp(cursor_text(), "1 0 64\n") == 0);
        finish_case(before);
    }
}

static void case_bad_header_logged_once(void)
{
    int before = failures;
    struct cs370_record r[] = {light(T0 + 1, 2.0f, 0)};
    char p[PATH_MAX];
    FILE *f;
    pid_t pid;

    use_case_dir("bad_header", "1");
    seg_path(p, sizeof(p), 1, 0);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) {
        for (int i = 0; i < 32; i++)
            fputc('x', f);
        fclose(f);
    }
    pid = start_rollup();
    sleep_ms(600); /* a dozen scans */
    CHECK(log_count("has a bad header") == 1);
    CHECK(kill(pid, 0) == 0); /* still running */
    make_segment(2, 0, r, 1); /* a newer segment: it moves on */
    CHECK(wait_rows(DAY, 1) == 1);
    CHECK(stop_rollup(pid) == 0);
    finish_case(before);
}

static void case_retention(void)
{
    int before = failures;
    char today[40], d1[40], d2[40];
    time_t now = time(NULL);
    pid_t pid;

    if (now < 1735689600) { /* this machine's clock is unset: the daemon skips retention */
        fprintf(stderr, "note: clock is before 2025, retention cases not applicable\n");
        return;
    }
    day_name(today, sizeof(today), now);
    day_name(d1, sizeof(d1), now - 86400);
    day_name(d2, sizeof(d2), now - 2 * 86400);

    /* Age: a file from 2020 goes, a recent one stays, a non-day file is untouched. */
    use_case_dir("retention_age", "1");
    make_out_dir();
    write_sized(out_dir, "roll-20200101.cs370r", 64);
    write_sized(out_dir, today, 64);
    write_text(out_dir, "notes.txt", "keep");
    pid = start_rollup();
    for (int i = 0; i < 100 && exists_in(out_dir, "roll-20200101.cs370r"); i++)
        sleep_ms(20);
    CHECK(!exists_in(out_dir, "roll-20200101.cs370r"));
    CHECK(log_has("rollup retention deleted roll-20200101.cs370r"));
    CHECK(exists_in(out_dir, today) && exists_in(out_dir, "notes.txt"));
    CHECK(stop_rollup(pid) == 0);
    finish_case(before);

    /* Size cap: three 64-byte files, cap 100 bytes: the two oldest go. */
    before = failures;
    use_case_dir("retention_bytes", "1");
    setenv("CS370_ROLLUP_MAX_BYTES", "100", 1);
    make_out_dir();
    write_sized(out_dir, today, 64);
    write_sized(out_dir, d1, 64);
    write_sized(out_dir, d2, 64);
    pid = start_rollup();
    for (int i = 0; i < 100 && (exists_in(out_dir, d1) || exists_in(out_dir, d2)); i++)
        sleep_ms(20);
    CHECK(!exists_in(out_dir, d2) && !exists_in(out_dir, d1) && exists_in(out_dir, today));
    CHECK(stop_rollup(pid) == 0);
    finish_case(before);
}

static void case_disk_full(void)
{
    int before = failures;
    struct cs370_record recs[] = {light(T0 + 1, 1.0f, 0), light(T0 + 61, 2.0f, 0)};
    char p[PATH_MAX];
    struct status s;
    pid_t pid;

    /* The day file is a symlink to /dev/full: every write fails ENOSPC. */
    use_case_dir("full", "1");
    make_out_dir();
    snprintf(p, sizeof(p), "%s/%s", out_dir, DAY);
    CHECK(symlink("/dev/full", p) == 0);
    make_segment(1, 0, recs, 2);
    pid = start_rollup();
    for (int i = 0; i < 100 && !log_has("rollup ENOSPC"); i++)
        sleep_ms(20);
    CHECK(log_has("rollup ENOSPC: could not append rows, writing stopped"));
    CHECK(get_status(pid, &s) == 0 && strcmp(s.state, "enospc") == 0);
    CHECK(kill(pid, 0) == 0); /* still alive for the supervisor */
    CHECK(stop_rollup(pid) == 0);
    CHECK(!exists_in(out_dir, "cursor")); /* nothing was acknowledged as done */
    finish_case(before);
}

int main(void)
{
    char cmd[PATH_MAX + 16];

    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }
    case_start_stop();
    case_rows_and_restart();
    case_open_minute_survives_restart();
    case_live_append_and_rotation();
    case_minute_across_segments();
    case_invalid_and_unclocked();
    case_segment_gone_and_bad_cursor();
    case_bad_header_logged_once();
    case_retention();
    case_disk_full();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", base);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", base);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_rollup_daemon: all passed\n");
    return 0;
}
