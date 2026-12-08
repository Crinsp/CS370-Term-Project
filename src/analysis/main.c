/*
 * analysis: the humidity recommendation (docs/design/10-analysis.md).
 *
 * Once a minute it reads the last 24 hours of the rollup's per-minute rows
 * ($CS370_DATA_DIR/rollup/roll-YYYYMMDD.cs370r, read-only) and the active
 * profile ($CS370_DATA_DIR/profiles), runs analysis.c, and atomically
 * replaces $CS370_RUN_DIR/analysis.json for the dashboard. It keeps no
 * state of its own: every run starts from the files, so a restart loses
 * nothing. It sends nothing anywhere and controls nothing.
 *
 * Logs (stderr, to the journal): a start line, "analysis alive ..." every
 * 30 s, one line per newly detected mist, one "analysis hourly ..." line
 * with the prediction each wall-clock hour (the evaluation compares these
 * with what RH actually did), and a line whenever the advice or the
 * available/unavailable state changes.
 *
 * Structure: one thread, a poll() loop over the signal self-pipe.
 * Signals: SIGTERM/SIGINT stop it (exit 0); SIGUSR1 prints a heartbeat now.
 * Exit 1 on a startup or poll failure.
 */
#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "analysis.h"
#include "ipc.h"
#include "profile.h"
#include "rollup.h"
#include "rss.h"

#define NS_PER_MS       1000000ull
#define NS_PER_S        1000000000ull
#define HEARTBEAT_NS    (30ull * NS_PER_S) /* CLAUDE.md: heartbeat within 60 s */
#define PERIOD_S_DEFAULT 60
#define DATA_SUBDIR     ".local/share/cs370/data" /* must match src/store/main.c */
#define PROFILES_SUBDIR "profiles"
#define MIN_WALL_S      1735689600u /* 2025-01-01: earlier means the clock was unset */
#define READ_BATCH      128
#define REJECT_LOG_MAX  8
#define JSON_BUFSZ      16384

struct analysis {
    char data_dir[PATH_MAX];
    char rollup_dir[PATH_MAX];
    char profiles_dir[PATH_MAX];
    char run_dir[PATH_MAX];
    uint64_t period_ns;
    uint64_t next_run_ns, next_heartbeat_ns;

    struct an_input in;   /* large: static storage, not the stack */
    struct an_result res;
    struct profile prof;

    /* What was last logged, so only changes are logged. */
    char last_reason[256];
    int last_available;
    enum an_advice last_advice;
    uint32_t last_mist_logged;
    int mist_seeded;
    int64_t last_hour_logged;

    uint64_t runs, rows_read, rejected, write_failures;
};

static struct analysis an;
static int sig_pipe[2] = {-1, -1};

/* ------------------------------------------------------------ utilities */

static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "analysis: clock_gettime: %s, exiting\n", strerror(errno));
        exit(1);
    }
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

static uint32_t wall_s(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        fprintf(stderr, "analysis: clock_gettime realtime: %s\n", strerror(errno));
        return 0;
    }
    return ts.tv_sec < 0 || (uint64_t)ts.tv_sec > UINT32_MAX ? 0 : (uint32_t)ts.tv_sec;
}

static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "analysis: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

static int resolve_data_dir(char *buf, size_t len)
{
    const char *env = getenv("CS370_DATA_DIR");
    int n;

    if (env && *env) {
        n = snprintf(buf, len, "%s", env);
    } else {
        const char *home = getenv("HOME");
        if (!home || !*home) {
            fprintf(stderr, "analysis: data dir: neither CS370_DATA_DIR nor HOME is set\n");
            return -1;
        }
        n = snprintf(buf, len, "%s/%s", home, DATA_SUBDIR);
    }
    if (n < 0 || (size_t)n >= len) {
        fprintf(stderr, "analysis: data dir: path too long\n");
        return -1;
    }
    return 0;
}

static int join(char *buf, size_t len, const char *dir, const char *name)
{
    int n = snprintf(buf, len, "%s/%s", dir, name);
    return n < 0 || (size_t)n >= len ? -1 : 0;
}

/* Appends at buf[off]; (size_t)-1 on overflow, sticky (as in the hub). */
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

/* A JSON string: quotes, backslashes and control characters escaped. */
static size_t append_str(char *buf, size_t cap, size_t off, const char *s)
{
    off = append_fmt(buf, cap, off, "\"");
    for (; *s && off != (size_t)-1; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            off = append_fmt(buf, cap, off, "\\%c", c);
        else if (c < 0x20)
            off = append_fmt(buf, cap, off, "\\u%04x", c);
        else
            off = append_fmt(buf, cap, off, "%c", c);
    }
    return append_fmt(buf, cap, off, "\"");
}

/* A number, or null when unknown: never a made-up 0. */
static size_t append_num(char *buf, size_t cap, size_t off, const char *key, double v)
{
    return isnan(v) || isinf(v) ? append_fmt(buf, cap, off, "\"%s\":null,", key)
                                : append_fmt(buf, cap, off, "\"%s\":%.2f,", key, v);
}

/* ------------------------------------------------------------- signals */

static void on_signal(int sig)
{
    int e = errno;
    unsigned char b = (unsigned char)sig;

    if (write(sig_pipe[1], &b, 1) < 0) {
        /* pipe full: a wakeup is already pending */
    }
    errno = e;
}

static void heartbeat(struct analysis *a, uint64_t now)
{
    fprintf(stderr,
            "analysis alive runs=%" PRIu64 " rows=%" PRIu64 " rejected=%" PRIu64
            " write_failures=%" PRIu64 " available=%d advice=%s mists=%zu fake=%d rss_kb=%ld\n",
            a->runs, a->rows_read, a->rejected, a->write_failures, a->last_available,
            an_advice_name(a->res.advice), a->res.n_mists, a->res.fake, cs370_rss_kb());
    a->next_heartbeat_ns = now + HEARTBEAT_NS;
}

static int handle_signals(struct analysis *a, uint64_t now)
{
    unsigned char sigs[16];
    ssize_t n;
    int stop = 0;

    while ((n = read(sig_pipe[0], sigs, sizeof(sigs))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (sigs[i] == SIGUSR1) {
                heartbeat(a, now);
            } else {
                fprintf(stderr, "analysis stopping on signal %d\n", sigs[i]);
                stop = 1;
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        fprintf(stderr, "analysis: read signal pipe: %s\n", strerror(errno));
    return stop;
}

/* --------------------------------------------------------------- input */

static void clear_input(struct an_input *in)
{
    struct an_series *s[3] = {&in->rh, &in->temp, &in->lux};

    for (int m = 0; m < 3; m++) {
        for (size_t i = 0; i < AN_WINDOW_MIN; i++)
            s[m]->v[i] = NAN;
        memset(s[m]->fake, 0, sizeof(s[m]->fake));
    }
}

/* Folds one day file's rows into the window. A missing file is normal (no
 * history that day). Later copies of a minute win, as in tools/history.py. */
static void read_day(struct analysis *a, uint32_t day_wall_s)
{
    struct rollup_row rows[READ_BATCH];
    char name[64], path[PATH_MAX];
    int fd;

    if (rollup_day_name(day_wall_s, name, sizeof(name)) != 0 ||
        join(path, sizeof(path), a->rollup_dir, name) != 0) {
        fprintf(stderr, "analysis: rollup file name for %" PRIu32 " failed\n", day_wall_s);
        return;
    }
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "analysis: open %s: %s\n", path, strerror(errno));
        return;
    }
    for (;;) {
        ssize_t n = read(fd, rows, sizeof(rows));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "analysis: read %s: %s\n", path, strerror(errno));
            break;
        }
        if (n == 0)
            break;
        /* A trailing partial row (rollup mid-append) is left out; the
         * next run reads the file from the start again. */
        for (size_t i = 0; i < (size_t)n / ROLLUP_ROW_SIZE; i++) {
            const struct rollup_row *r = &rows[i];
            struct an_series *s;
            uint32_t idx;

            if (!rollup_row_valid(r)) {
                if (++a->rejected <= REJECT_LOG_MAX)
                    fprintf(stderr, "analysis rejected invalid rollup row in %s\n", name);
                continue;
            }
            a->rows_read++;
            if (r->minute_s < a->in.start_s)
                continue;
            idx = (r->minute_s - a->in.start_s) / 60;
            if (idx >= AN_WINDOW_MIN)
                continue;
            s = r->metric == ROLLUP_RH ? &a->in.rh : r->metric == ROLLUP_TEMP ? &a->in.temp
                                                                              : &a->in.lux;
            s->v[idx] = r->n_used ? r->mean : NAN;
            s->fake[idx] = r->n_fake > 0;
        }
        if ((size_t)n % ROLLUP_ROW_SIZE)
            break;
    }
    close_fd(&fd, path);
}

static int lamp_on_at(const struct profile *p, uint32_t t)
{
    time_t tt = (time_t)t;
    struct tm tm;
    int h;

    if (!p->has_lamp)
        return 1;
    if (!localtime_r(&tt, &tm))
        return 1;
    h = tm.tm_hour;
    return p->lamp_on_hour < p->lamp_off_hour ? h >= p->lamp_on_hour && h < p->lamp_off_hour
                                              : h >= p->lamp_on_hour || h < p->lamp_off_hour;
}

/* Loads the active profile. 0 on success; -1 with a reason for the user. */
static int load_profile(struct analysis *a, char *reason, size_t len)
{
    char name[PROFILE_NAME_MAX + 1], err[PROFILE_ERR_MAX];
    int rc = profile_active_name(a->profiles_dir, name, sizeof(name));

    if (rc == 1) {
        snprintf(reason, len, "No active profile is set.");
        return -1;
    }
    if (rc != 0) {
        snprintf(reason, len, "The active profile pointer cannot be read.");
        return -1;
    }
    if (profile_load(a->profiles_dir, name, &a->prof, err, sizeof(err)) != 0) {
        snprintf(reason, len, "Profile %s cannot be loaded: %s", name, err);
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------- output */

static size_t append_result(char *buf, size_t cap, size_t off, const struct analysis *a)
{
    const struct an_result *r = &a->res;
    const struct profile *p = &a->prof;

    off = append_fmt(buf, cap, off, "\"profile\":\"%s\",\"fake\":%s,\"advice\":\"%s\",",
                     p->name, r->fake ? "true" : "false", an_advice_name(r->advice));
    off = append_num(buf, cap, off, "rh_min", a->in.rh_min);
    off = append_num(buf, cap, off, "rh_max", a->in.rh_max);
    off = append_num(buf, cap, off, "night_rh_min", a->in.night_rh_min);
    off = append_num(buf, cap, off, "recommended_rh_after_mist", r->rec_peak);
    off = append_num(buf, cap, off, "recommended_rh_avg", r->rec_avg);
    off = append_num(buf, cap, off, "suggested_interval_min", r->suggested_interval_min);
    off = append_num(buf, cap, off, "interval_min", r->interval_min);
    off = append_fmt(buf, cap, off, "\"interval_source\":\"%s\",",
                     r->interval_from_profile ? "profile"
                     : isnan(r->interval_min) ? "unknown" : "detected");
    off = append_num(buf, cap, off, "threshold_trigger_every_min", r->threshold_every_min);
    off = append_num(buf, cap, off, "rh_now", r->rh_now);
    off = append_num(buf, cap, off, "rh_min_now", r->rh_min_now);
    off = append_num(buf, cap, off, "predicted_low_rh", r->predicted_low);
    off = append_fmt(buf, cap, off, "\"horizon_min\":%" PRId32 ",\"next_mist_known\":%s,",
                     r->horizon_min, r->next_mist_known ? "true" : "false");
    off = append_fmt(buf, cap, off, "\"minutes_to_below_min\":%" PRId32 ",", r->minutes_to_below_min);
    off = append_num(buf, cap, off, "drying_rate_day_per_h", r->slope_day * 60.0);
    off = append_num(buf, cap, off, "drying_rate_night_per_h", r->slope_night * 60.0);
    off = append_fmt(buf, cap, off, "\"dry_downs_day\":%zu,\"dry_downs_night\":%zu,"
                     "\"mists_detected\":%zu,", r->n_seg_day, r->n_seg_night, r->n_mists);
    off = r->last_mist_s ? append_fmt(buf, cap, off, "\"last_mist_at\":%" PRIu32 ",", r->last_mist_s)
                         : append_fmt(buf, cap, off, "\"last_mist_at\":null,");
    off = append_num(buf, cap, off, "median_mist_rise", r->median_rise);
    off = append_num(buf, cap, off, "median_mist_peak", r->median_peak);
    off = append_fmt(buf, cap, off, "\"lamp_schedule\":%s,\"hours\":[",
                     p->has_lamp ? "true" : "false");
    for (size_t h = 0; h < AN_HOURS; h++) {
        const struct an_hour *o = &r->hours[h];
        int16_t tmin = o->day || !p->has_night ? p->temp_min : p->night_temp_min;
        int16_t tmax = o->day || !p->has_night ? p->temp_max : p->night_temp_max;

        off = append_fmt(buf, cap, off, "%s{\"start\":%" PRIu32 ",\"day\":%s,\"fake\":%s,",
                         h ? "," : "", o->start_s, o->day ? "true" : "false",
                         o->fake ? "true" : "false");
        off = append_num(buf, cap, off, "rh", o->rh);
        off = append_num(buf, cap, off, "temp", o->temp);
        off = append_num(buf, cap, off, "lux", o->lux);
        off = append_num(buf, cap, off, "rh_rec", o->rh_rec);
        off = append_fmt(buf, cap, off, "\"temp_rec_min\":%.1f,\"temp_rec_max\":%.1f}",
                         tmin / 10.0, tmax / 10.0);
    }
    return append_fmt(buf, cap, off, "],");
}

/* Atomically replaces <run_dir>/analysis.json (temp, fsync, rename), the
 * same idiom as the hub's status.json. The dashboard treats a file that
 * stops changing as stale, so a failed write is logged and left at that. */
static void write_json(struct analysis *a, uint32_t wall, const char *reason)
{
    static char buf[JSON_BUFSZ];
    char path[PATH_MAX], tmp[PATH_MAX];
    size_t off;
    int fd = -1, ok = 0;

    off = append_fmt(buf, sizeof(buf), 0, "{\"generated_at\":%" PRIu32 ",\"available\":%s,",
                     wall, reason ? "false" : "true");
    if (reason)
    {
        off = append_fmt(buf, sizeof(buf), off, "\"reason\":");
        off = append_str(buf, sizeof(buf), off, reason);
        off = append_fmt(buf, sizeof(buf), off, ",");
    }
    else
        off = append_result(buf, sizeof(buf), off, a);
    off = append_fmt(buf, sizeof(buf), off, "\"advisory_only\":true}\n");
    if (off == (size_t)-1) {
        fprintf(stderr, "analysis: analysis.json buffer too small, skipping write\n");
        a->write_failures++;
        return;
    }
    if (join(path, sizeof(path), a->run_dir, "analysis.json") != 0 ||
        join(tmp, sizeof(tmp), a->run_dir, ".analysis.json.tmp") != 0) {
        fprintf(stderr, "analysis: analysis.json path too long\n");
        a->write_failures++;
        return;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        fprintf(stderr, "analysis: open %s: %s\n", tmp, strerror(errno));
        goto out;
    }
    if (write(fd, buf, off) != (ssize_t)off) {
        fprintf(stderr, "analysis: write %s: %s\n", tmp, strerror(errno));
        goto out;
    }
    if (fsync(fd) != 0) {
        fprintf(stderr, "analysis: fsync %s: %s\n", tmp, strerror(errno));
        goto out;
    }
    close_fd(&fd, tmp);
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "analysis: rename %s to %s: %s\n", tmp, path, strerror(errno));
        goto out;
    }
    ok = 1;
out:
    close_fd(&fd, tmp);
    if (!ok) {
        a->write_failures++;
        if (unlink(tmp) != 0 && errno != ENOENT)
            fprintf(stderr, "analysis: unlink %s: %s\n", tmp, strerror(errno));
    }
}

static void log_changes(struct analysis *a, uint32_t wall, const char *reason)
{
    const struct an_result *r = &a->res;

    if (reason) {
        if (a->last_available || strcmp(reason, a->last_reason) != 0)
            fprintf(stderr, "analysis unavailable: %s\n", reason);
        a->last_available = 0;
        snprintf(a->last_reason, sizeof(a->last_reason), "%s", reason);
        return;
    }
    if (a->last_available != 1)
        fprintf(stderr, "analysis available profile=%s\n", a->prof.name);
    a->last_available = 1;
    a->last_reason[0] = '\0';
    if (r->advice != a->last_advice)
        fprintf(stderr, "analysis advice %s -> %s\n", an_advice_name(a->last_advice),
                an_advice_name(r->advice));
    a->last_advice = r->advice;
    /* One line per newly detected mist, with that mist's own rise and peak.
     * The first available run only notes the latest mist: after a restart it
     * was already logged, and counting it again would inflate the soak's
     * detection count. */
    if (!a->mist_seeded) {
        a->last_mist_logged = r->last_mist_s;
        a->mist_seeded = 1;
    } else if (r->last_mist_s && r->last_mist_s != a->last_mist_logged) {
        fprintf(stderr, "analysis mist detected at=%" PRIu32 " rise=%.1f peak=%.1f fake=%d\n",
                r->last_mist_s, r->last_rise, r->last_peak, r->fake);
        a->last_mist_logged = r->last_mist_s;
    }
    if ((int64_t)(wall / 3600) != a->last_hour_logged) {
        a->last_hour_logged = wall / 3600;
        fprintf(stderr,
                "analysis hourly rh_now=%.1f predicted_low=%.1f horizon_min=%" PRId32
                " next_mist_known=%d rec_after_mist=%.1f rec_avg=%.1f dry_day_per_h=%.2f"
                " dry_night_per_h=%.2f dry_downs=%zu/%zu mists=%zu advice=%s fake=%d\n",
                r->rh_now, r->predicted_low, r->horizon_min, r->next_mist_known, r->rec_peak,
                r->rec_avg, r->slope_day * 60.0, r->slope_night * 60.0, r->n_seg_day,
                r->n_seg_night, r->n_mists, an_advice_name(r->advice), r->fake);
    }
}

/* One analysis pass: input, run, write, log. */
static void run_once(struct analysis *a)
{
    char reason[256];
    uint32_t wall = wall_s();
    const char *why = NULL;

    a->runs++;
    if (wall < MIN_WALL_S) {
        why = "The Pi's clock is not set yet, so the history cannot be lined up.";
    } else if (load_profile(a, reason, sizeof(reason)) != 0) {
        why = reason;
    } else {
        struct an_input *in = &a->in;

        clear_input(in);
        in->now_s = wall;
        in->start_s = (wall / 3600) * 3600 - (AN_HOURS - 1) * 3600;
        in->rh_min = a->prof.rh_min / 10.0;
        in->rh_max = a->prof.rh_max / 10.0;
        in->night_rh_min = a->prof.has_night ? a->prof.night_rh_min / 10.0 : in->rh_min;
        in->night_rh_max = a->prof.has_night ? a->prof.night_rh_max / 10.0 : in->rh_max;
        in->has_mist = a->prof.has_mist;
        in->mist_every_min = a->prof.mist_every_min;
        tzset();
        for (size_t i = 0; i < AN_WINDOW_MIN; i++)
            in->day[i] = (uint8_t)lamp_on_at(&a->prof, in->start_s + (uint32_t)i * 60);
        /* The window can span two UTC days. */
        read_day(a, in->start_s);
        if (in->start_s / 86400 != wall / 86400)
            read_day(a, wall);
        an_run(in, &a->res);
    }
    if (why)
        memset(&a->res, 0, sizeof(a->res));
    write_json(a, wall, why);
    log_changes(a, wall, why);
}

/* ------------------------------------------------------------ the loop */

static int poll_timeout_ms(const struct analysis *a, uint64_t now)
{
    uint64_t next = a->next_run_ns < a->next_heartbeat_ns ? a->next_run_ns : a->next_heartbeat_ns;
    uint64_t ms;

    if (next <= now)
        return 0;
    ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

static int serve(struct analysis *a)
{
    struct pollfd pfd = {.fd = sig_pipe[0], .events = POLLIN};
    uint64_t now = now_ns();

    fprintf(stderr, "analysis start data=%s run=%s period_s=%" PRIu64 "\n", a->data_dir,
            a->run_dir, (uint64_t)(a->period_ns / NS_PER_S));
    heartbeat(a, now);
    a->next_run_ns = now;
    for (;;) {
        int rc = poll(&pfd, 1, poll_timeout_ms(a, now_ns()));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "analysis: poll: %s\n", strerror(errno));
            return 1;
        }
        now = now_ns();
        if (rc > 0 && handle_signals(a, now))
            return 0;
        if (now >= a->next_run_ns) {
            run_once(a);
            a->next_run_ns = now + a->period_ns;
        }
        if (now >= a->next_heartbeat_ns)
            heartbeat(a, now);
    }
}

static int init(struct analysis *a)
{
    const char *env = getenv("CS370_ANALYSIS_PERIOD_S");
    uint64_t period = PERIOD_S_DEFAULT;

    a->last_available = -1; /* log the first state either way */
    a->last_advice = AN_INSUFFICIENT;
    a->last_hour_logged = -1;
    if (env && *env) {
        char *end;
        unsigned long long v;
        errno = 0;
        v = strtoull(env, &end, 10);
        /* At most 120 s: the dashboard calls analysis.json stale after 180 s. */
        if (errno || *end || env[0] == '-' || v < 1 || v > 120)
            fprintf(stderr, "analysis: CS370_ANALYSIS_PERIOD_S=%s is not 1 to 120, using %d\n",
                    env, PERIOD_S_DEFAULT);
        else
            period = v;
    }
    a->period_ns = period * NS_PER_S;
    if (resolve_data_dir(a->data_dir, sizeof(a->data_dir)) != 0 ||
        join(a->rollup_dir, sizeof(a->rollup_dir), a->data_dir, ROLLUP_SUBDIR) != 0 ||
        join(a->profiles_dir, sizeof(a->profiles_dir), a->data_dir, PROFILES_SUBDIR) != 0) {
        fprintf(stderr, "analysis: data paths too long or unset\n");
        return -1;
    }
    if (cs370_run_dir(a->run_dir, sizeof(a->run_dir)) != 0)
        return -1; /* logged by ipc.c */
    return 0;
}

static int install_signals(void)
{
    struct sigaction sa;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "analysis: pipe2: %s\n", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "analysis: sigaction: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

int main(void)
{
    struct analysis *a = &an;
    int status = 1;

    if (init(a) != 0 || install_signals() != 0)
        goto out;
    status = serve(a);
out:
    close_fd(&sig_pipe[0], "signal pipe");
    close_fd(&sig_pipe[1], "signal pipe");
    fprintf(stderr, "analysis exit status=%d runs=%" PRIu64 " rejected=%" PRIu64 "\n", status,
            a->runs, a->rejected);
    return status;
}
