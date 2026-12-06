/*
 * Unit tests for light_i2c.c. Mostly light_lux() on known channel counts
 * (docs/DESIGN.md section 5's lux formula): pure math, no I2C bus or
 * hardware involved. light_i2c_init()/light_i2c_read_channels()'s actual
 * register traffic needs real (or at least ioctl-capable) hardware to
 * exercise -- verified against the real TSL2591 by hand instead (see the
 * PR's Pi evidence) -- but light_i2c_init()'s own fd handling on a
 * failing call can be, and is, tested directly against /dev/null, no
 * hardware required.
 */
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>

#include "light_i2c.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

/* Independent of light_i2c.c's own LIGHT_CPL on purpose, as a
 * cross-check against the formula; if light_i2c.c's ATIME_ms/gain ever
 * change, update this to match or the two will silently drift apart. */
#define CPL (100.0 * 25.0 / 408.0) /* ATIME_ms=100, G=25: light_i2c.c's fixed startup config */

static int approx(float got, double want)
{
    return fabs((double)got - want) < 1e-4;
}

/* A typical dim-room reading (this project's own real Pi evidence: c0=20,
 * c1=5), matched against the formula computed independently here. */
static void test_lux_normal(void)
{
    int saturated = -1;
    float lux = light_lux(20, 5, &saturated);
    double want = ((20.0 - 5.0) * (1.0 - 5.0 / 20.0)) / CPL;

    CHECK(approx(lux, want));
    CHECK(!saturated);
}

/* Total darkness: both channels 0. Guarded as a special case in
 * light_i2c.c (c0 == 0 would otherwise divide by zero); must still come
 * back as a plain 0 lux, not NaN or a crash. */
static void test_lux_both_zero(void)
{
    int saturated = -1;
    float lux = light_lux(0, 0, &saturated);

    CHECK(lux == 0.0f);
    CHECK(isfinite(lux));
    CHECK(!saturated);
}

/* Equal, nonzero channel counts: the formula's own algebraic zero
 * ((C0-C1)^2/C0 with C0==C1), not the c0==0 special case -- a real
 * reading (e.g. pure IR with no visible component) can land here. */
static void test_lux_equal_channels(void)
{
    int saturated = -1;
    float lux = light_lux(500, 500, &saturated);

    CHECK(lux == 0.0f);
    CHECK(!saturated);
}

/* C1 greater than C0 cannot happen with a working sensor, but the
 * formula must not go negative or crash on it: algebraically
 * (C0-C1)^2/C0 is always >= 0, so this still comes back as a small
 * positive, finite lux, not clamped-away or undefined. */
static void test_lux_c1_greater_than_c0(void)
{
    int saturated = -1;
    float lux = light_lux(10, 20, &saturated);
    double want = ((10.0 - 20.0) * (1.0 - 20.0 / 10.0)) / CPL; /* = 100/10 / CPL */

    CHECK(lux >= 0.0f);
    CHECK(isfinite(lux));
    CHECK(approx(lux, want));
    CHECK(!saturated);
}

/* A saturated C0 (the 100 ms integration time's ADC max, light_i2c.c's
 * LIGHT_SATURATED_COUNT) is flagged, whatever C1 is. */
static void test_lux_saturated_c0(void)
{
    int saturated = -1;
    float lux = light_lux(36863, 100, &saturated);

    CHECK(saturated);
    CHECK(isfinite(lux) && lux >= 0.0f);
}

/* A saturated C1 is flagged the same way, even with a C0 well above it
 * (C1 cannot normally exceed C0, but the saturation check itself must
 * not depend on their relative order). */
static void test_lux_saturated_c1(void)
{
    int saturated = -1;
    float lux = light_lux(40000, 36863, &saturated);

    CHECK(saturated);
    CHECK(isfinite(lux) && lux >= 0.0f);
}

/* One count under the saturation threshold is not flagged: the check is
 * >=, not >, so this pins the boundary itself. */
static void test_lux_just_under_saturation(void)
{
    int saturated = -1;

    light_lux(36862, 100, &saturated);
    CHECK(!saturated);
}

/* Counts this process's own open fds via /proc/self/fd, so a test can
 * check a call under test neither leaked one nor closed one it did not
 * open: two calls bracketing it net to zero extra fds either way. */
static int count_open_fds(void)
{
    DIR *d = opendir("/proc/self/fd");
    struct dirent *e;
    int n = 0;

    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.')
            n++;
    }
    closedir(d);
    return n;
}

/* light_i2c_init()'s failure path (ioctl(I2C_SLAVE) failing after open()
 * already succeeded) must not leak the fd it opened. /dev/null opens
 * fine but is not an I2C char device, so I2C_SLAVE fails on it with
 * ENOTTY -- exercising exactly the goto fail: close(fd) path without any
 * real hardware. */
static void test_init_closes_fd_on_failure(void)
{
    int before = count_open_fds();
    int fd;

    CHECK(before >= 0);
    fd = light_i2c_init("/dev/null");
    CHECK(fd < 0);
    CHECK(count_open_fds() == before);
}

/* light_decide() on a successful read: fills lux and reports the
 * saturation flag, same as light_lux() alone would -- this is the
 * seam light_real_sample() calls, so exercising it here is exercising
 * exactly what the daemon does with a successful read. */
static void test_decide_ok(void)
{
    float lux = -1.0f;
    int saturated = -1;
    enum light_outcome o = light_decide(0, 0, 20, 5, &lux, &saturated);

    CHECK(o == LIGHT_OK);
    CHECK(!saturated);
    CHECK(approx(lux, ((20.0 - 5.0) * (1.0 - 5.0 / 20.0)) / CPL));
}

static void test_decide_ok_saturated(void)
{
    float lux = -1.0f;
    int saturated = -1;
    enum light_outcome o = light_decide(0, 0, 36863, 100, &lux, &saturated);

    CHECK(o == LIGHT_OK);
    CHECK(saturated);
}

/* The bug this whole seam exists to prevent: a failed read with errno
 * EAGAIN (AVALID not set yet) must come back LIGHT_NOT_READY, not
 * LIGHT_ERROR -- light_real_sample() keeps the fd open and does not
 * log it as an I2C error only because of this distinction. */
static void test_decide_not_ready(void)
{
    float lux = -1.0f;
    int saturated = -1;
    enum light_outcome o = light_decide(-1, EAGAIN, 0, 0, &lux, &saturated);

    CHECK(o == LIGHT_NOT_READY);
    CHECK(lux == 0.0f);
    CHECK(!saturated);
}

/* Any other errno on a failed read is a genuine error -- light_decide()
 * must not confuse it with LIGHT_NOT_READY, or a real bus fault would
 * never force the reinit it needs. */
static void test_decide_error(void)
{
    float lux = -1.0f;
    int saturated = -1;
    enum light_outcome o = light_decide(-1, EIO, 0, 0, &lux, &saturated);

    CHECK(o == LIGHT_ERROR);
    CHECK(lux == 0.0f);
    CHECK(!saturated);
}

int main(void)
{
    test_lux_normal();
    test_lux_both_zero();
    test_lux_equal_channels();
    test_lux_c1_greater_than_c0();
    test_lux_saturated_c0();
    test_lux_saturated_c1();
    test_lux_just_under_saturation();
    test_init_closes_fd_on_failure();
    test_decide_ok();
    test_decide_ok_saturated();
    test_decide_not_ready();
    test_decide_error();

    if (failures == 0)
        puts("test_light_i2c: ok");
    return failures ? 1 : 0;
}
