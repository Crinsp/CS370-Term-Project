/*
 * Integration test: runs the analysis binary as a child process against
 * rollup rows and profiles the test writes, and checks analysis.json, the
 * log lines and the exit status. Each case gets its own data and run dir;
 * the daemon's stderr goes to analysis.log there and is printed if the
 * case fails. The daemon runs every second (CS370_ANALYSIS_PERIOD_S=1).
 * Rows are stamped relative to the real clock, because the daemon reads
 * the 24 hours before "now".
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "rollup.h"

#ifndef ANALYSIS_BIN
#error "build with -DANALYSIS_BIN='\"path/to/analysis\"' (the Makefile does)"
#endif

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static char base[] = "/tmp/cs370-test-analysis-daemon-XXXXXX";
static char case_dir[256], data_dir[300], roll_dir[320], prof_dir[320], run_dir[300];
static char log_path[PATH_MAX], json_path[PATH_MAX];

static void sleep_ms(int ms)
{
    struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

static const char *slurp(const char *path)
{
    static char buf[1 << 16];
    FILE *f = fopen(path, "r");
    size_t n = 0;

    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
    }
    buf[n] = '\0';
    return buf;
}

static int count_in(const char *path, const char *needle)
{
    const char *p = slurp(path);
    int n = 0;

    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += strlen(needle);
    }
    return n;
}

static void use_case_dir(const char *name)
{
    snprintf(case_dir, sizeof(case_dir), "%s/%s", base, name);
    snprintf(data_dir, sizeof(data_dir), "%s/data", case_dir);
    snprintf(roll_dir, sizeof(roll_dir), "%s/rollup", data_dir);
    snprintf(prof_dir, sizeof(prof_dir), "%s/profiles", data_dir);
    snprintf(run_dir, sizeof(run_dir), "%s/run", case_dir);
    snprintf(log_path, sizeof(log_path), "%s/analysis.log", case_dir);
    snprintf(json_path, sizeof(json_path), "%s/analysis.json", run_dir);
    if (mkdir(case_dir, 0700) != 0 || mkdir(data_dir, 0700) != 0 || mkdir(roll_dir, 0700) != 0 ||
        mkdir(prof_dir, 0700) != 0 || mkdir(run_dir, 0700) != 0)
        perror("mkdir case dirs");
    setenv("CS370_DATA_DIR", data_dir, 1);
    setenv("CS370_RUN_DIR", run_dir, 1);
    setenv("CS370_ANALYSIS_PERIOD_S", "1", 1);
}

static void finish_case(int failures_before)
{
    char cmd[PATH_MAX + 16];

    if (failures != failures_before) {
        fprintf(stderr, "---- %s ----\n%s----\n", log_path, slurp(log_path));
        fprintf(stderr, "---- %s ----\n%s----\n", json_path, slurp(json_path));
    }
    snprintf(cmd, sizeof(cmd), "rm -rf %s", case_dir);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", case_dir);
}

static void write_text(const char *dir, const char *name, const char *text)
{
    char path[PATH_MAX];
    FILE *f;

    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "w");
    CHECK(f != NULL);
    if (f) {
        CHECK(fputs(text, f) >= 0);
        fclose(f);
    }
}

#define PROFILE_OK                                                                     \
    "format=1\nname=tank\nspecies_preset=custom\ntarget_rh_min=50\ntarget_rh_max=70\n" \
    "target_temp_min=24\ntarget_temp_max=26\nmist_every_min=60\nmist_run_s=120\n"

/* Three hours of rows ending a minute ago: RH mists to 66 every 60 minutes
 * and falls 0.1 %RH a minute (so each mist is a 5.9 %RH rise); temp 25, lux 300. */
static void write_rows(int fake)
{
    uint32_t now = (uint32_t)time(NULL) / 60 * 60;

    for (uint32_t m = 180; m >= 1; m--) {
        uint32_t t = now - m * 60;
        float vals[3] = {(float)(66.0 - 0.1 * (double)((t / 60) % 60)), 25.0f, 300.0f};
        struct rollup_row rows[3];

        for (int k = 0; k < 3; k++) {
            memset(&rows[k], 0, sizeof(rows[k]));
            rows[k].minute_s = t;
            rows[k].metric = (uint8_t)k;
            rows[k].n_total = rows[k].n_used = 30;
            rows[k].n_fake = fake ? 30 : 0;
            rows[k].min = rows[k].max = rows[k].mean = vals[k];
            rollup_row_seal(&rows[k]);
        }
        CHECK(rollup_append(roll_dir, rows, 3) == 0);
    }
}

static pid_t start(void)
{
    pid_t pid = fork();

    if (pid == 0) {
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        close(fd);
        execl(ANALYSIS_BIN, "analysis", (char *)NULL);
        _exit(127);
    }
    for (int i = 0; i < 500 && count_in(log_path, "analysis alive ") == 0; i++)
        sleep_ms(10);
    CHECK(count_in(log_path, "analysis alive ") > 0); /* heartbeat right at start */
    return pid;
}

/* Waits until analysis.json contains needle (it is rewritten every second). */
static int wait_json(const char *needle)
{
    for (int i = 0; i < 400; i++) {
        if (strstr(slurp(json_path), needle))
            return 1;
        sleep_ms(10);
    }
    return 0;
}

static int stop(pid_t pid)
{
    int st;

    kill(pid, SIGTERM);
    for (int i = 0; i < 300; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid)
            return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        sleep_ms(10);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

static void case_no_profile(void)
{
    int before = failures;
    pid_t pid;

    use_case_dir("no-profile");
    pid = start();
    CHECK(wait_json("\"available\":false"));
    CHECK(strstr(slurp(json_path), "No active profile") != NULL);
    CHECK(strstr(slurp(json_path), "\"advisory_only\":true") != NULL);
    CHECK(count_in(log_path, "analysis unavailable: No active profile") == 1); /* once, not per run */
    sleep_ms(1500);
    CHECK(count_in(log_path, "analysis unavailable: No active profile") == 1);

    /* SIGUSR1: an extra heartbeat; still running. */
    int hb = count_in(log_path, "analysis alive ");
    kill(pid, SIGUSR1);
    for (int i = 0; i < 100 && count_in(log_path, "analysis alive ") <= hb; i++)
        sleep_ms(10);
    CHECK(count_in(log_path, "analysis alive ") > hb);

    CHECK(stop(pid) == 0);
    CHECK(count_in(log_path, "analysis exit status=0") == 1);
    finish_case(before);
}

/* The heartbeat's rss_kb is this process's own memory, not a peak carried
 * across exec. systemd starts a service through systemd-executor, which
 * grows to about 12 MB and then execs the daemon; with getrusage's
 * ru_maxrss every daemon on the Pi reported that 12324 kB forever. Here
 * the child touches 64 MB before its exec, the same shape: the daemon must
 * still report its own few MB. */
static void case_rss_is_own(void)
{
    int before = failures;
    pid_t pid;
    const char *p, *last = NULL;
    long rss = -1;

    use_case_dir("rss");
    pid = fork();
    if (pid == 0) {
        size_t big = 64u << 20;
        char *mem = malloc(big);
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (!mem || fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        close(fd);
        /* Resident, then dropped by the exec. Through volatile: at -O2 an
         * unread memset (and the malloc) are optimised away entirely. */
        for (size_t i = 0; i < big; i += 4096)
            ((volatile char *)mem)[i] = 1;
        /* The kernel batches RSS counters per task; getrusage() syncs them,
         * as a long-running systemd-executor's have been by the time it
         * execs. Without it the peak is not visible across exec at all. */
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) != 0)
            _exit(127);
        execl(ANALYSIS_BIN, "analysis", (char *)NULL);
        _exit(127);
    }
    CHECK(pid > 0);
    if (pid <= 0)
        return;
    for (int i = 0; i < 500 && count_in(log_path, "analysis alive ") == 0; i++)
        sleep_ms(10);
    for (p = slurp(log_path); (p = strstr(p, "rss_kb=")) != NULL; p++)
        last = p;
    if (last)
        rss = strtol(last + strlen("rss_kb="), NULL, 10);
    CHECK(rss > 0);
    CHECK(rss < 32 * 1024);
    CHECK(stop(pid) == 0);
    finish_case(before);
}

static void case_live_result(void)
{
    int before = failures;
    pid_t pid;
    const char *j;
    int hours = 0;

    use_case_dir("live");
    write_text(prof_dir, "tank.profile", PROFILE_OK);
    write_text(prof_dir, "active", "tank\n");
    write_rows(0);
    pid = start();
    CHECK(wait_json("\"available\":true"));
    j = slurp(json_path);
    CHECK(strstr(j, "\"profile\":\"tank\"") != NULL);
    CHECK(strstr(j, "\"fake\":false,\"advice\":\"ok\"") != NULL);
    CHECK(strstr(j, "\"interval_source\":\"profile\"") != NULL);
    {
        const char *v = strstr(j, "\"recommended_rh_after_mist\":");
        double peak = v ? strtod(v + strlen("\"recommended_rh_after_mist\":"), NULL) : 0;
        CHECK(peak > 57.9 && peak < 58.1); /* 50 + margin 2 + 0.1 %RH/min * 60 min */
    }
    CHECK(strstr(j, "\"rh_now\":null") == NULL);
    for (const char *p = j; (p = strstr(p, "{\"start\":")) != NULL; p++)
        hours++;
    CHECK(hours == 24);
    CHECK(count_in(log_path, "analysis available profile=tank") == 1);
    CHECK(count_in(log_path, "analysis hourly ") >= 1);
    /* The mists in the data were there before the daemon started: the first
     * run notes them without logging, so a restart can't re-count them. */
    CHECK(count_in(log_path, "analysis mist detected at=") == 0);
    CHECK(stop(pid) == 0);
    finish_case(before);
}

static void case_fake_rows(void)
{
    int before = failures;
    pid_t pid;

    use_case_dir("fake");
    write_text(prof_dir, "tank.profile", PROFILE_OK);
    write_text(prof_dir, "active", "tank\n");
    write_rows(1);
    pid = start();
    CHECK(wait_json("\"available\":true"));
    CHECK(strstr(slurp(json_path), "\"fake\":true,\"advice\"") != NULL);
    CHECK(stop(pid) == 0);
    finish_case(before);
}

static void case_bad_profile_and_bad_row(void)
{
    int before = failures;
    pid_t pid;
    char path[PATH_MAX];
    FILE *f;
    struct rollup_row junk;

    use_case_dir("bad");
    /* species_preset error text contains quotes: they must be escaped. */
    write_text(prof_dir, "tank.profile",
               "format=1\nname=tank\nspecies_preset=BAD\ntarget_rh_min=50\ntarget_rh_max=70\n"
               "target_temp_min=24\ntarget_temp_max=26\n");
    write_text(prof_dir, "active", "tank\n");
    pid = start();
    CHECK(wait_json("\"available\":false"));
    CHECK(strstr(slurp(json_path), "\\\"custom\\\"") != NULL);

    /* Fix the profile, add data with a corrupt row: it recovers, and the
     * bad row is counted and logged, not used. */
    write_text(prof_dir, "tank.profile", PROFILE_OK);
    write_rows(0);
    memset(&junk, 0xab, sizeof(junk));
    char name[64];
    CHECK(rollup_day_name((uint32_t)time(NULL), name, sizeof(name)) == 0);
    snprintf(path, sizeof(path), "%s/%s", roll_dir, name);
    f = fopen(path, "ab");
    CHECK(f != NULL);
    if (f) {
        CHECK(fwrite(&junk, sizeof(junk), 1, f) == 1);
        fclose(f);
    }
    CHECK(wait_json("\"available\":true"));
    CHECK(count_in(log_path, "analysis rejected invalid rollup row") >= 1);
    CHECK(stop(pid) == 0);
    finish_case(before);
}

static void case_bad_run_dir(void)
{
    int before = failures;
    pid_t pid;
    int st = 0;

    use_case_dir("bad-run-dir");
    setenv("CS370_RUN_DIR", "/nonexistent-parent/cs370", 1);
    pid = fork();
    if (pid == 0) {
        int fd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(127);
        close(fd);
        execl(ANALYSIS_BIN, "analysis", (char *)NULL);
        _exit(127);
    }
    CHECK(waitpid(pid, &st, 0) == pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 1); /* a startup failure is exit 1 */
    finish_case(before);
}

int main(void)
{
    char cmd[PATH_MAX + 16];

    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }
    case_no_profile();
    case_rss_is_own();
    case_live_result();
    case_fake_rows();
    case_bad_profile_and_bad_row();
    case_bad_run_dir();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", base);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", base);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_analysis_daemon: all passed\n");
    return 0;
}
