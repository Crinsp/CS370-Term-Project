/*
 * sensord <dht|light>: samples one source at its design rate and forwards
 * sealed records to the hub on $CS370_RUN_DIR/hub.sock (docs/DESIGN.md
 * section 1, IPC contract).
 *
 * Fake vs. real: CS370_FAKE_SENSORS=1/0 overrides; otherwise fake unless
 * /proc/device-tree/model says this is a Raspberry Pi (same rule as
 * sensors/__init__.py's get_sensors(), so a dev machine and the Pi agree).
 * dht's real backend reads the kernel's dht11 IIO driver through sysfs
 * (dht_iio.c, docs/DESIGN.md section 5); light's real backend reads the
 * TSL2591 over raw I2C (light_i2c.c, same section).
 *
 * sensord does not buffer. While the hub is down, or its socket is full,
 * every sample is dropped and counted (never held for later); seq still
 * increments on a dropped sample, so the gap it leaves is visible once the
 * hub is back. Reconnection uses the shared backoff (ipc.h): 500 ms,
 * doubling to 8 s.
 *
 * Structure: one thread, one poll() loop, the same shape as hub/store: the
 * signal self-pipe, then the hub connection when one is up. Once connected,
 * every fd is non-blocking, so a hub that accepts and then stalls cannot
 * block sampling. connect() itself is still a blocking call (ipc.c has no
 * non-blocking connect), so a hub whose accept backlog is full could stall
 * it briefly; fixing that is ipc.c's call, shared with hub and store, and
 * out of this change's scope.
 *
 * Missing hardware is not a startup failure (issue #81): with no dht11 IIO
 * device or no TSL2591, sensord stays up, sends a MISSING record every
 * period (so the hub and dashboard can say the source is dead), and
 * retries finding/initializing the device with backoff, 500 ms doubling
 * to 8 s, logging only on an actual attempt.
 *
 * Signals: SIGTERM/SIGINT stop it; SIGUSR1 prints a heartbeat line now.
 * Exit codes: 0 after SIGTERM/SIGINT, 1 on a startup (run dir, signals),
 * poll or clock failure, 2 on a bad command line.
 *
 * File layout (each section only uses what is defined above it):
 *   1. constants and types   4. fake/real generators   7. poll loop
 *   2. small utilities       5. status logging         8. lifecycle and main()
 *   3. signals                6. hub link
 */
#define _GNU_SOURCE /* pipe2 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "dht_iio.h"
#include "ipc.h"
#include "light_i2c.h"
#include "record.h"
#include "rss.h"

/* ------------------------------------------------------------------------
 * 1. Constants and types
 * ---------------------------------------------------------------------- */

#define NS_PER_MS    1000000ull
#define NS_PER_S     1000000000ull
#define HEARTBEAT_NS (30ull * NS_PER_S) /* CLAUDE.md: heartbeat within 60 s */
#define DROP_LOG_NS  (10ull * NS_PER_S) /* at most one drop line per 10 s */
#define DHT_PERIOD_NS (2ull * NS_PER_S) /* 0.5 Hz, docs/DESIGN.md */
#define LIGHT_PERIOD_NS (NS_PER_S / 2)  /* 2 Hz, docs/DESIGN.md */

/* The TSL2591's first conversion after ENABLE takes about 100 ms
 * (light_i2c.c); delaying the very first real sample by this much avoids
 * a startup sample landing inside that window and coming back MISSING
 * for no real reason. Margin over the datasheet figure, not tied to it. */
#define LIGHT_INIT_SETTLE_NS (120ull * NS_PER_MS)

#define FAKE_PI      3.14159265358979323846

/* Fake generator bounds (docs/DESIGN.md's SUSPECT ranges give plenty of
 * headroom; these stay comfortably inside them): DHT11 temp/RH drift by at
 * most one step per sample, and lux follows a 0..MAX daylight curve. */
#define FAKE_TEMP_LO_C      18.0
#define FAKE_TEMP_HI_C      32.0
#define FAKE_TEMP_STEP_C     0.3
#define FAKE_RH_LO_PCT      30.0
#define FAKE_RH_HI_PCT      85.0
#define FAKE_RH_STEP_PCT     1.0
#define FAKE_LUX_MAX       400.0
#define FAKE_LUX_NOISE_MAX   5.0
#define FAKE_TEMP_START_C   24.0
#define FAKE_RH_START_PCT   50.0

/* record.h stores temp_c/rh as degC/%RH x10. */
#define RECORD_TENTHS 10.0

/* Real DHT11 SUSPECT bounds (docs/DESIGN.md section 4), in record.h's x10
 * units: implausible absolute value, or too large a jump from the
 * previous sample. */
#define DHT_SUSPECT_TEMP_LO_X10     0   /* 0 degC */
#define DHT_SUSPECT_TEMP_HI_X10   500   /* 50 degC */
#define DHT_SUSPECT_RH_LO_X10     200   /* 20 %RH */
#define DHT_SUSPECT_RH_HI_X10     900   /* 90 %RH */
#define DHT_SUSPECT_TEMP_STEP_X10  50   /* 5 degC */
#define DHT_SUSPECT_RH_STEP_X10   200   /* 20 %RH */

/* After this many consecutive misses, forget the last-known reading
 * rather than compare the next good one against it: a real change across
 * a long outage would otherwise get flagged SUSPECT by the rate-of-change
 * check for no reason, right when the data finally starts flowing again.
 * Expressed in sample periods from DESIGN.md's 60 s DEAD threshold over
 * DHT_PERIOD_NS, so the two can't quietly drift apart. CS370_DHT_MISS_FORGET
 * overrides it for tests. */
#define DHT_MISS_FORGET_DEFAULT ((uint32_t)(60ull * NS_PER_S / DHT_PERIOD_NS))

enum { SLOT_SIG, SLOT_HUB, POLL_MAX };

/* One process samples exactly one source, at that source's design rate. */
struct source_cfg {
    const char *name;
    enum cs370_record_source id;
    uint64_t period_ns;
};

static const struct source_cfg SOURCES[] = {
    {"dht", CS370_SOURCE_DHT, DHT_PERIOD_NS},     /* 0.5 Hz */
    {"light", CS370_SOURCE_LIGHT, LIGHT_PERIOD_NS}, /* 2 Hz */
};

/* All sensord state. hub_fd is -1 when unset, so cleanup can close whatever
 * exists without tracking how far startup got. */
struct sensord {
    const struct source_cfg *src;
    int fake;                   /* 1: fake_sample(); 0: a real backend (dht/light_real_sample()) */
    int hub_fd;                 /* connection to hub.sock (non-blocking), or -1 */
    struct cs370_backoff backoff;
    uint64_t next_connect_ns;   /* earliest next hub connect attempt (monotonic) */
    uint64_t next_sample_ns;    /* when the next sample is due (monotonic) */
    uint64_t next_heartbeat_ns; /* when the next periodic heartbeat is due */
    uint64_t last_drop_log_ns;  /* when the drop total was last logged */
    uint64_t logged_dropped;    /* the drop total that line reported */
    uint64_t dropped;           /* samples that never reached the hub */
    uint64_t sent;              /* samples delivered to the hub */
    uint32_t seq;               /* per-source sequence number */
    double fake_temp_c;         /* DHT fake state: drifts slowly like a real room */
    double fake_rh;
    char dht_dir[PATH_MAX];     /* real DHT: the iio device dir dht_iio_find() found */
    uint32_t dht_miss_streak;   /* real DHT: consecutive failed reads */
    uint32_t dht_miss_forget;   /* real DHT: streak length that forgets have_last_dht */
    int have_last_dht;          /* real DHT: 1 once last_temp_c/last_rh hold a reading */
    int16_t last_temp_c;        /* real DHT: previous sample, for the rate-of-change check */
    uint16_t last_rh;
    int light_fd;               /* real light: open TSL2591 fd (light_i2c_init()), or -1 */
    struct cs370_backoff hw_backoff; /* real dht/light: device find/init retry delay */
    uint64_t next_hw_retry_ns;  /* earliest next find/init attempt while the device is absent */
    uint32_t light_not_ready_streak; /* real light: consecutive LIGHT_NOT_READY results */
    char hub_path[PATH_MAX];
};

static struct sensord sensord;
static int sig_pipe[2] = {-1, -1};

/* ------------------------------------------------------------------------
 * 2. Small utilities
 * ---------------------------------------------------------------------- */

/* As in hub/store: CLOCK_MONOTONIC failing means something is badly wrong
 * and every timer here depends on it, so exit rather than run on bogus
 * time. The kernel closes our fds; the next start reconnects from scratch. */
static uint64_t now_ns(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        fprintf(stderr, "sensord: clock_gettime: %s, exiting\n", strerror(errno));
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Wall-clock seconds for the record; advisory, so a failure is logged and
 * recorded as 0 (same treatment as store's wall_s()). */
static uint32_t wall_s(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        fprintf(stderr, "sensord: clock_gettime realtime: %s\n", strerror(errno));
        return 0;
    }
    return (uint32_t)ts.tv_sec;
}

static void close_fd(int *fd, const char *what)
{
    if (*fd >= 0 && close(*fd) != 0)
        fprintf(stderr, "sensord: close %s: %s\n", what, strerror(errno));
    *fd = -1;
}

static int set_nonblock(int fd)
{
    int fl = fcntl(fd, F_GETFL);

    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
        fprintf(stderr, "sensord: fcntl O_NONBLOCK: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* True if /proc/device-tree/model says this is a Raspberry Pi; same check
 * as sensors/__init__.py's on_pi(), so the C and Python sides agree about
 * which machine is "real hardware". Any read failure means "not a Pi",
 * same as the Python side's except OSError: return False. */
static int on_pi(void)
{
    char buf[128];
    FILE *f = fopen("/proc/device-tree/model", "r");
    size_t n;

    if (!f)
        return 0;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    if (n == 0 && ferror(f))
        fprintf(stderr, "sensord: read /proc/device-tree/model: %s\n", strerror(errno));
    if (fclose(f) != 0)
        fprintf(stderr, "sensord: close /proc/device-tree/model: %s\n", strerror(errno));
    buf[n] = '\0';
    return strstr(buf, "Raspberry Pi") != NULL;
}

/* CS370_FAKE_SENSORS=1/0 overrides; anything else (unset, or any other
 * value) falls back to on_pi(), same rule as sensors/__init__.py. */
static int use_fake(void)
{
    const char *env = getenv("CS370_FAKE_SENSORS");

    if (env && strcmp(env, "1") == 0)
        return 1;
    if (env && strcmp(env, "0") == 0)
        return 0;
    return !on_pi();
}

/* $CS370_DHT_IIO_BASE, or the kernel's real sysfs path; the override lets
 * a test point dht_iio_find()/dht_iio_read() at a fake tree instead of
 * real hardware. */
static const char *dht_iio_base(void)
{
    const char *env = getenv("CS370_DHT_IIO_BASE");

    return (env && *env) ? env : DHT_IIO_DEFAULT_BASE;
}

/* $CS370_LIGHT_I2C_BUS, or the kernel's real I2C device node. Unlike
 * CS370_DHT_IIO_BASE, there is no fake-tree test use for this today (an
 * I2C bus cannot be stood in for by a plain directory the way sysfs
 * could be); it exists mainly for parity and in case the bus ever moves. */
static const char *light_i2c_bus(void)
{
    const char *env = getenv("CS370_LIGHT_I2C_BUS");

    return (env && *env) ? env : LIGHT_I2C_DEFAULT_BUS;
}

/* Parses env as a decimal in [1, max] into *out; unset, empty, zero,
 * malformed or over max logs a warning and leaves *out at the default
 * (same pattern as store's CS370_SEGLOG_MAX_BYTES/CS370_RETENTION_DAYS
 * overrides). */
static void env_override_u32(const char *env_name, uint32_t max, uint32_t *out)
{
    const char *env = getenv(env_name);
    unsigned long v;
    char *end;

    if (!env || !*env)
        return;
    errno = 0;
    v = strtoul(env, &end, 10);
    if (errno != 0 || *end != '\0' || v == 0 || v > max) {
        fprintf(stderr, "sensord: %s=%s is not a number from 1 to %" PRIu32 ", using the default\n",
                env_name, env, max);
        return;
    }
    *out = (uint32_t)v;
}

/* How many consecutive DHT misses forget the last-known reading;
 * CS370_DHT_MISS_FORGET overrides DHT_MISS_FORGET_DEFAULT so a test does
 * not need to wait out a real ~60 s outage. */
static uint32_t dht_miss_forget_streak(void)
{
    uint32_t v = DHT_MISS_FORGET_DEFAULT;

    env_override_u32("CS370_DHT_MISS_FORGET", 100000u, &v);
    return v;
}

/* A device find/init attempt just failed: no new attempt before the next
 * backoff delay (500 ms doubling to 8 s), so an absent sensor costs one
 * log line per attempt, not one per sample. */
static void hw_retry_later(struct sensord *s, uint64_t now)
{
    s->next_hw_retry_ns = now + cs370_backoff_next(&s->hw_backoff) * NS_PER_MS;
}

/* A device find/init attempt succeeded: the next failure starts the backoff
 * from its minimum again. */
static void hw_retry_reset(struct sensord *s)
{
    cs370_backoff_reset(&s->hw_backoff);
    s->next_hw_retry_ns = 0;
}

/* ------------------------------------------------------------------------
 * 3. Signals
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

/* ------------------------------------------------------------------------
 * 4. Fake/real generators
 * ---------------------------------------------------------------------- */

static double frand(double lo, double hi)
{
    return lo + (hi - lo) * ((double)rand() / (double)RAND_MAX);
}

/* Moves value by a small random step, staying inside [lo, hi]; same idea as
 * sensors/fake.py's _drift(), so the fake DHT reading moves slowly like a
 * real room instead of jumping around. */
static double drift(double value, double max_step, double lo, double hi)
{
    double v = value + frand(-max_step, max_step);

    if (v < lo)
        v = lo;
    if (v > hi)
        v = hi;
    return v;
}

/* Bright around midday, dark at night, plus a little sensor noise; same
 * curve as sensors/fake.py's _daylight_lux(), evaluated in C so sensord
 * needs no Python. Always finite and >= 0, as cs370_record_valid() requires. */
static double fake_lux(uint32_t wall)
{
    time_t t = (time_t)wall;
    struct tm tmv;
    double hour, daylight;

    /* A failure would leave tmv uninitialized; fall back to midday rather
     * than compute from garbage. Not logged: it would fire at the sample
     * rate (up to 2 Hz), and this is effectively unreachable (a valid
     * time_t with no usable timezone data). */
    hour = localtime_r(&t, &tmv) != NULL ? tmv.tm_hour + tmv.tm_min / 60.0 : 12.0;
    daylight = sin((hour - 6.0) / 12.0 * FAKE_PI);
    if (daylight < 0.0)
        daylight = 0.0;
    return daylight * FAKE_LUX_MAX + frand(0.0, FAKE_LUX_NOISE_MAX);
}

/* Fills r with a sealed fake record for s->src, zero-filled per record.h's
 * rules (only the fields that apply to this source are nonzero). */
static void fake_sample(struct sensord *s, struct cs370_record *r, uint64_t mono, uint32_t wall)
{
    memset(r, 0, sizeof(*r));
    r->mono_ns = mono;
    r->seq = s->seq;
    r->wall_s = wall;
    r->source = (uint8_t)s->src->id;
    r->flags = CS370_FLAG_FAKE;
    if (s->src->id == CS370_SOURCE_DHT) {
        s->fake_temp_c = drift(s->fake_temp_c, FAKE_TEMP_STEP_C, FAKE_TEMP_LO_C, FAKE_TEMP_HI_C);
        s->fake_rh = drift(s->fake_rh, FAKE_RH_STEP_PCT, FAKE_RH_LO_PCT, FAKE_RH_HI_PCT);
        r->temp_c = (int16_t)lround(s->fake_temp_c * RECORD_TENTHS);
        r->rh = (uint16_t)lround(s->fake_rh * RECORD_TENTHS);
    } else {
        r->lux = (float)fake_lux(wall);
    }
    cs370_record_seal(r);
}

/* 1 if temp_c/rh are implausible on their own, or jumped too far from the
 * previous sample (docs/DESIGN.md section 4); 0 otherwise. The rate-of-
 * change half is skipped until a first reading establishes a previous
 * value to compare against. */
static int dht_suspect(const struct sensord *s, int16_t temp_c, uint16_t rh)
{
    if (temp_c < DHT_SUSPECT_TEMP_LO_X10 || temp_c > DHT_SUSPECT_TEMP_HI_X10)
        return 1;
    if (rh < DHT_SUSPECT_RH_LO_X10 || rh > DHT_SUSPECT_RH_HI_X10)
        return 1;
    if (s->have_last_dht) {
        int32_t dtemp = (int32_t)temp_c - (int32_t)s->last_temp_c;
        int32_t drh = (int32_t)rh - (int32_t)s->last_rh;

        if (dtemp > DHT_SUSPECT_TEMP_STEP_X10 || dtemp < -DHT_SUSPECT_TEMP_STEP_X10)
            return 1;
        if (drh > DHT_SUSPECT_RH_STEP_X10 || drh < -DHT_SUSPECT_RH_STEP_X10)
            return 1;
    }
    return 0;
}

/* Looks for the dht11 IIO device, at most once per backoff delay. Returns 1
 * once s->dht_dir names it, 0 while it is still absent (or it is not yet
 * time to look again). A failed attempt logs the fixed DESIGN.md line with
 * errno appended, so a permissions problem or a mid-scan readdir() error
 * isn't indistinguishable from a plain missing overlay. */
static int dht_find(struct sensord *s, uint64_t now)
{
    if (now < s->next_hw_retry_ns)
        return 0;
    if (dht_iio_find(s->dht_dir, sizeof(s->dht_dir), dht_iio_base()) != 0) {
        int e = errno;

        s->dht_dir[0] = '\0';
        fprintf(stderr, "sensord dht no iio device errno=%d (%s)\n", e, strerror(e));
        hw_retry_later(s, now);
        return 0;
    }
    fprintf(stderr, "sensord dht iio device found %s\n", s->dht_dir);
    hw_retry_reset(s);
    return 1;
}

/* Fills r with one real DHT11 reading via dht_iio_read(), zero-filled per
 * record.h's rules. A failed read becomes a MISSING record (CLAUDE.md:
 * never a zero reading standing in for "no reading") and is counted and
 * logged as a consecutive-miss streak, reset by the next good read; the
 * streak, not a flat per-call line, is what the dashboard and the log
 * both need (DESIGN.md's failure-mode table: `dht miss n=<consecutive>`),
 * with dht_iio_read()'s errno appended for field debugging. Past
 * dht_miss_forget consecutive misses, have_last_dht is cleared: a real
 * change across a long outage must not come back flagged SUSPECT just
 * because it is compared against a reading from before the gap. A
 * successful read updates the last-known values unconditionally (used by
 * dht_suspect()'s rate-of-change check on the next call), whether or not
 * this one was itself SUSPECT.
 *
 * dht_iio_read() is a blocking sysfs read, called here from inside the
 * daemon's poll loop: the kernel dht11 driver can take tens of ms to
 * answer, which delays SIGTERM handling and hub servicing by about that
 * much. Acceptable at the DHT's 2 s period; not something a 2 Hz source
 * sharing this code path could get away with. */
static void dht_real_sample(struct sensord *s, struct cs370_record *r, uint64_t mono, uint32_t wall)
{
    int16_t temp_c;
    uint16_t rh;

    memset(r, 0, sizeof(*r));
    r->mono_ns = mono;
    r->seq = s->seq;
    r->wall_s = wall;
    r->source = CS370_SOURCE_DHT;

    if (s->dht_dir[0] == '\0' && !dht_find(s, mono)) {
        r->flags = CS370_FLAG_MISSING; /* no device yet (issue #81) */
        cs370_record_seal(r);
        return;
    }
    if (dht_iio_read(s->dht_dir, &temp_c, &rh) != 0) {
        int e = errno;

        r->flags = CS370_FLAG_MISSING;
        s->dht_miss_streak++;
        fprintf(stderr, "dht miss n=%" PRIu32 " errno=%d (%s)\n", s->dht_miss_streak, e,
                strerror(e));
        if (s->dht_miss_streak >= s->dht_miss_forget)
            s->have_last_dht = 0;
        cs370_record_seal(r);
        return;
    }
    if (s->dht_miss_streak > 0)
        fprintf(stderr, "dht recovered after n=%" PRIu32 " misses\n", s->dht_miss_streak);
    s->dht_miss_streak = 0;
    r->temp_c = temp_c;
    r->rh = rh;
    if (dht_suspect(s, temp_c, rh))
        r->flags |= CS370_FLAG_SUSPECT;
    s->have_last_dht = 1;
    s->last_temp_c = temp_c;
    s->last_rh = rh;
    cs370_record_seal(r);
}

/* If this many consecutive samples come back LIGHT_NOT_READY, force a
 * reinit anyway: self-healing for a wedged chip or a lost ENABLE write,
 * where AVALID would otherwise never set and light_decide() alone would
 * report "not ready" forever (visibly, as MISSING, but never
 * recovering). A real "not ready" clears on the very next sample
 * (light_i2c.c's ~100 ms vs. this source's period), so this many in a
 * row already means something is actually wrong, not just slow. */
#define LIGHT_NOT_READY_MAX 5u

/* Fills r with one real TSL2591 reading. If s->light_fd is down (never
 * opened successfully, or closed after a previous failure), reinit is
 * attempted first, right here before the read -- DESIGN.md's
 * failure-mode table's "reinit device" -- but no sooner than the init
 * backoff allows (an unplugged sensor is retried at 500 ms doubling to
 * 8 s, not logged at the 2 Hz sample rate). light_decide() (light_i2c.c)
 * turns the read into one of: a good reading (lux filled, SUSPECT if
 * saturated -- the only SUSPECT rule issue #31 asks for, docs/DESIGN.md
 * section 4); LIGHT_NOT_READY, logged as "light not ready yet" and not
 * treated as an error (fd kept open: reiniting here would only restart
 * the same conversion right before the next sample's read, repeating
 * this forever -- a past bug); or LIGHT_ERROR, logged as
 * `light err errno=<n>` (that table's fixed line) with which step
 * failed, fd closed so the next sample retries init. Either failure is
 * a MISSING record. LIGHT_NOT_READY_MAX consecutive LIGHT_NOT_READY
 * results force a reinit anyway, in case AVALID genuinely never sets. */
static void light_real_sample(struct sensord *s, struct cs370_record *r, uint64_t mono, uint32_t wall)
{
    uint16_t c0 = 0, c1 = 0;
    int rc, read_errno = 0;
    float lux;
    int saturated;

    memset(r, 0, sizeof(*r));
    r->mono_ns = mono;
    r->seq = s->seq;
    r->wall_s = wall;
    r->source = CS370_SOURCE_LIGHT;

    if (s->light_fd < 0) {
        if (mono < s->next_hw_retry_ns) {
            r->flags = CS370_FLAG_MISSING; /* backing off between init attempts */
            cs370_record_seal(r);
            return;
        }
        s->light_fd = light_i2c_init(light_i2c_bus());
        if (s->light_fd < 0) {
            int e = errno;

            fprintf(stderr, "light err errno=%d (%s) step=init\n", e, strerror(e));
            hw_retry_later(s, mono);
            r->flags = CS370_FLAG_MISSING;
            cs370_record_seal(r);
            return;
        }
        hw_retry_reset(s);
    }

    rc = light_i2c_read_channels(s->light_fd, &c0, &c1);
    if (rc != 0)
        read_errno = errno;
    switch (light_decide(rc, read_errno, c0, c1, &lux, &saturated)) {
    case LIGHT_OK:
        s->light_not_ready_streak = 0;
        r->lux = lux;
        if (saturated)
            r->flags |= CS370_FLAG_SUSPECT;
        break;
    case LIGHT_NOT_READY:
        r->flags = CS370_FLAG_MISSING;
        s->light_not_ready_streak++;
        if (s->light_not_ready_streak < LIGHT_NOT_READY_MAX) {
            fprintf(stderr, "light not ready yet, retrying\n");
        } else {
            fprintf(stderr, "light not ready after n=%" PRIu32 ", reiniting anyway\n",
                    s->light_not_ready_streak);
            light_i2c_close(s->light_fd);
            s->light_fd = -1;
            s->light_not_ready_streak = 0;
        }
        break;
    case LIGHT_ERROR:
        r->flags = CS370_FLAG_MISSING;
        s->light_not_ready_streak = 0;
        fprintf(stderr, "light err errno=%d (%s) step=read\n", read_errno, strerror(read_errno));
        light_i2c_close(s->light_fd);
        s->light_fd = -1; /* next sample retries light_i2c_init() */
        break;
    }
    cs370_record_seal(r);
}

/* ------------------------------------------------------------------------
 * 5. Status logging
 * ---------------------------------------------------------------------- */

/* Logs the drop total, at most once per DROP_LOG_NS unless forced. Does
 * nothing when the total has not changed since the last line. Same
 * debounce as the hub's log_drops(): the first drop after a quiet period is
 * logged at once, and "force" is used on reconnect so the final total is
 * always reported. */
static void log_drops(struct sensord *s, uint64_t now, int force)
{
    if (s->dropped == s->logged_dropped)
        return;
    if (!force && s->logged_dropped && now - s->last_drop_log_ns < DROP_LOG_NS)
        return;
    fprintf(stderr, "sensord %s hub lost, dropped=%" PRIu64 "\n", s->src->name, s->dropped);
    s->logged_dropped = s->dropped;
    s->last_drop_log_ns = now;
}

static void heartbeat(struct sensord *s, uint64_t now)
{
    fprintf(stderr,
            "sensord %s alive sent=%" PRIu64 " dropped=%" PRIu64 " hub=%s fake=%d rss_kb=%ld\n",
            s->src->name, s->sent, s->dropped, s->hub_fd >= 0 ? "up" : "down", s->fake,
            cs370_rss_kb());
    s->next_heartbeat_ns = now + HEARTBEAT_NS;
}

/* Drains the signal pipe. Returns 1 if a stop signal arrived. */
static int handle_signals(struct sensord *s, uint64_t now)
{
    unsigned char sigs[16];
    ssize_t n;
    int stop = 0;

    while ((n = read(sig_pipe[0], sigs, sizeof(sigs))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (sigs[i] == SIGUSR1) {
                heartbeat(s, now);
            } else {
                fprintf(stderr, "sensord %s stopping on signal %d\n", s->src->name, sigs[i]);
                stop = 1;
            }
        }
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
        fprintf(stderr, "sensord: read signal pipe: %s\n", strerror(errno));
    return stop;
}

/* ------------------------------------------------------------------------
 * 6. Hub link: connect, retry with backoff, sample delivery
 * ---------------------------------------------------------------------- */

/* The hub connection is gone (closed, send/recv error, or its socket is
 * full and we do not buffer). Closes it and arms the backoff timer; a
 * sample taken before the next successful connect is dropped and counted
 * by take_sample(), which also logs it via log_drops(). */
static void hub_lost(struct sensord *s, uint64_t now)
{
    uint32_t d;

    close_fd(&s->hub_fd, "hub");
    d = cs370_backoff_next(&s->backoff);
    s->next_connect_ns = now + d * NS_PER_MS;
}

/* One connect attempt to hub.sock. On success, makes the fd non-blocking,
 * resets the backoff, and flushes any pending drop total so the count is
 * reported before fresh samples start flowing again. */
static void try_connect(struct sensord *s, uint64_t now)
{
    int fd = cs370_connect(s->hub_path);

    if (fd < 0) {
        uint32_t d = cs370_backoff_next(&s->backoff);
        s->next_connect_ns = now + d * NS_PER_MS;
        return; /* cs370_connect already logged anything unexpected */
    }
    if (set_nonblock(fd) != 0) {
        close_fd(&fd, "hub");
        s->next_connect_ns = now + cs370_backoff_next(&s->backoff) * NS_PER_MS;
        return;
    }
    s->hub_fd = fd;
    cs370_backoff_reset(&s->backoff);
    fprintf(stderr, "sensord %s hub connected\n", s->src->name);
    log_drops(s, now, 1);
}

/* The hub never sends sensord anything; POLLIN here means it closed (recv
 * == 0) or something went wrong. A real or oversized message is logged and
 * ignored rather than treated as a loss, since the connection itself is
 * still fine. */
static void handle_hub_readable(struct sensord *s, uint64_t now)
{
    struct cs370_record junk;
    int n = cs370_recv_record(s->hub_fd, &junk);

    if (n == 1) {
        fprintf(stderr, "sensord %s hub sent unexpected data, ignored\n", s->src->name);
        return;
    }
    if (n == 0) {
        hub_lost(s, now);
        return;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return;
    if (errno == EMSGSIZE) {
        fprintf(stderr, "sensord %s hub sent unexpected data, ignored\n", s->src->name);
        return;
    }
    hub_lost(s, now);
}

/* Takes one sample and either delivers it or drops it. seq always advances,
 * even on a drop, so the gap is visible once the hub is back (DESIGN.md).
 * sensord never buffers: not connected, or EAGAIN/EWOULDBLOCK (the hub's
 * socket is full), both count as a drop rather than holding the record.
 * EINTR just retries the same send. Any other send error means the hub
 * connection itself is gone. */
static void take_sample(struct sensord *s, uint64_t now)
{
    struct cs370_record r;

    if (s->fake)
        fake_sample(s, &r, now, wall_s());
    else if (s->src->id == CS370_SOURCE_DHT)
        dht_real_sample(s, &r, now, wall_s());
    else
        light_real_sample(s, &r, now, wall_s());
    s->seq++;

    if (s->hub_fd < 0) {
        s->dropped++;
        log_drops(s, now, 0);
        return;
    }
    for (;;) {
        if (cs370_send_record(s->hub_fd, &r) == 0) {
            s->sent++;
            return;
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            s->dropped++;
            log_drops(s, now, 0);
            return;
        }
        s->dropped++;
        hub_lost(s, now);
        log_drops(s, now, 0);
        return;
    }
}

/* Takes the sample(s) due by now. Normally that is at most one: the next
 * one is simply rescheduled a period ahead. But if the process stalled
 * (SIGSTOP, a scheduling or load spike) for more than a full period, do not
 * burst out a backlog of samples that would all carry the same mono_ns (and
 * inflate `dropped` while the hub happens to be down): take exactly one
 * sample now and resynchronize the schedule to it, so the stall costs one
 * sample's worth of gap, not a flood. */
static void take_due_samples(struct sensord *s, uint64_t now)
{
    if (now < s->next_sample_ns)
        return;
    if (now - s->next_sample_ns >= s->src->period_ns)
        s->next_sample_ns = now;
    take_sample(s, now);
    s->next_sample_ns += s->src->period_ns;
}

/* ------------------------------------------------------------------------
 * 7. Poll loop
 * ---------------------------------------------------------------------- */

/* How long poll() may sleep, in ms (rounded up so a timer is never early):
 * until the next sample, heartbeat, or (while the hub is down) reconnect
 * attempt, whichever comes first. 0 if a timer is already due. */
static int poll_timeout_ms(const struct sensord *s, uint64_t now)
{
    uint64_t next = s->next_sample_ns < s->next_heartbeat_ns ? s->next_sample_ns
                                                              : s->next_heartbeat_ns;

    if (s->hub_fd < 0 && s->next_connect_ns < next)
        next = s->next_connect_ns;
    if (next <= now)
        return 0;
    uint64_t ms = (next - now + NS_PER_MS - 1) / NS_PER_MS;
    return ms > INT_MAX ? INT_MAX : (int)ms;
}

/* Serves until a stop signal (returns 0) or a poll failure (returns 1).
 * Each round: poll, then signals (stop breaks out), hub events, due
 * samples, the hub reconnect timer, the heartbeat timer. A poll()
 * interrupted by a signal (EINTR) simply starts the round again. */
static int sensord_run(struct sensord *s)
{
    struct pollfd pfd[POLL_MAX];
    uint64_t now;

    fprintf(stderr, "sensord %s start hub=%s fake=%d\n", s->src->name, s->hub_path, s->fake);
    now = now_ns();
    s->next_sample_ns = now;
    if (!s->fake && s->src->id == CS370_SOURCE_LIGHT)
        s->next_sample_ns += LIGHT_INIT_SETTLE_NS; /* let the first real conversion finish */
    heartbeat(s, now);
    try_connect(s, now);

    for (;;) {
        nfds_t nfds = s->hub_fd >= 0 ? SLOT_HUB + 1 : SLOT_HUB;

        pfd[SLOT_SIG] = (struct pollfd){.fd = sig_pipe[0], .events = POLLIN};
        if (nfds > SLOT_HUB)
            pfd[SLOT_HUB] = (struct pollfd){.fd = s->hub_fd, .events = POLLIN};
        int rc = poll(pfd, nfds, poll_timeout_ms(s, now_ns()));
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "sensord: poll: %s\n", strerror(errno));
            return 1;
        }
        now = now_ns();

        if ((pfd[SLOT_SIG].revents & POLLIN) && handle_signals(s, now))
            break;
        if (nfds > SLOT_HUB && pfd[SLOT_HUB].revents)
            handle_hub_readable(s, now);
        take_due_samples(s, now);
        if (s->hub_fd < 0 && now >= s->next_connect_ns)
            try_connect(s, now);
        if (now >= s->next_heartbeat_ns)
            heartbeat(s, now);
    }

    return 0;
}

/* ------------------------------------------------------------------------
 * 8. Lifecycle
 * ---------------------------------------------------------------------- */

/* Puts s in its start state (hub_fd -1, backoffs at their minimum, fake
 * state at a plausible mid-range) and resolves hub.sock's path. When fake
 * is 0, also tries once to bring up that source's real backend: for dht,
 * dht_find(); for light, light_i2c_init() (any failure -- wrong/missing
 * device, bad ID register -- is logged as `light err errno=<n>`, DESIGN.md
 * failure-mode table's line for an I2C error). Neither is a startup
 * failure (issue #81): the daemon starts anyway, sends MISSING records,
 * and the sample functions retry with backoff. Returns 0, or -1 if the run
 * dir or hub.sock path cannot be resolved (already logged).
 * light_i2c_init() closes its own fd before returning -1, so a failed
 * attempt leaves no fd of s's own open. */
static int sensord_init(struct sensord *s, const struct source_cfg *src, int fake)
{
    char dir[PATH_MAX];

    s->src = src;
    s->fake = fake;
    s->hub_fd = -1;
    s->seq = 0;
    s->sent = 0;
    s->dropped = 0;
    s->logged_dropped = 0;
    s->last_drop_log_ns = 0;
    s->fake_temp_c = FAKE_TEMP_START_C;
    s->fake_rh = FAKE_RH_START_PCT;
    s->dht_dir[0] = '\0';
    s->dht_miss_streak = 0;
    s->dht_miss_forget = dht_miss_forget_streak();
    s->have_last_dht = 0;
    s->light_fd = -1;
    s->light_not_ready_streak = 0;
    cs370_backoff_reset(&s->backoff);
    hw_retry_reset(s);

    if (cs370_run_dir(dir, sizeof(dir)) != 0 ||
        cs370_sock_path(s->hub_path, sizeof(s->hub_path), dir, CS370_HUB_SOCK) != 0)
        return -1;

    if (fake)
        return 0;

    if (src->id == CS370_SOURCE_DHT) {
        (void)dht_find(s, now_ns());
    } else {
        s->light_fd = light_i2c_init(light_i2c_bus());
        if (s->light_fd < 0) {
            int e = errno;

            fprintf(stderr, "light err errno=%d (%s) step=init\n", e, strerror(e));
            hw_retry_later(s, now_ns());
        }
    }
    return 0;
}

static int install_signals(void)
{
    struct sigaction sa;

    if (pipe2(sig_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        fprintf(stderr, "sensord: pipe2: %s\n", strerror(errno));
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGTERM, &sa, NULL) != 0 || sigaction(SIGINT, &sa, NULL) != 0 ||
        sigaction(SIGUSR1, &sa, NULL) != 0) {
        fprintf(stderr, "sensord: sigaction: %s\n", strerror(errno));
        return -1;
    }
    return 0;
}

/* Releases everything: hub connection, the real light backend's I2C fd if
 * one is open, signal pipe. Safe on a partly started sensord because
 * unset fds are -1. Logs the exit status last. */
static void sensord_shutdown(struct sensord *s, int status)
{
    close_fd(&s->hub_fd, "hub");
    close_fd(&s->light_fd, "light i2c");
    close_fd(&sig_pipe[0], "signal pipe");
    close_fd(&sig_pipe[1], "signal pipe");
    fprintf(stderr, "sensord %s exit status=%d sent=%" PRIu64 " dropped=%" PRIu64 "\n",
            s->src->name, status, s->sent, s->dropped);
}

static const struct source_cfg *parse_args(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s <dht|light>\n", argc > 0 ? argv[0] : "sensord");
        return NULL;
    }
    for (size_t i = 0; i < sizeof(SOURCES) / sizeof(SOURCES[0]); i++) {
        if (strcmp(argv[1], SOURCES[i].name) == 0)
            return &SOURCES[i];
    }
    fprintf(stderr, "usage: %s <dht|light>\n", argv[0]);
    return NULL;
}

/* parse args -> fake/real decision -> init -> signals -> serve -> shutdown;
 * cleanup runs on every path once s is initialized. Both sources have a
 * real backend now (dht_iio.c, light_i2c.c); sensord_init() brings up
 * whichever one fake selects. */
int main(int argc, char **argv)
{
    struct sensord *s = &sensord;
    const struct source_cfg *src = parse_args(argc, argv);
    int status = 1;
    int fake;

    if (!src)
        return 2;
    fake = use_fake();
    srand((unsigned)(time(NULL) ^ (long)getpid()));

    if (sensord_init(s, src, fake) != 0 || install_signals() != 0)
        goto out;
    status = sensord_run(s);

out:
    sensord_shutdown(s, status);
    return status;
}
