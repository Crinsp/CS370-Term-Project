/* Tests for src/analysis/analysis.c on synthetic series with known answers. */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "analysis.h"

static int failures;

#define CHECK(c)                                                              \
    do {                                                                      \
        if (!(c)) {                                                           \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
            failures++;                                                       \
        }                                                                     \
    } while (0)

#define NEAR(a, b, tol) (fabs((double)(a) - (double)(b)) <= (tol))

#define T0 1765000800u /* a multiple of 3600 */

static struct an_input in;
static struct an_result out;

static void reset(double rh_min, double rh_max, double mist_every)
{
    memset(&in, 0, sizeof(in));
    for (size_t i = 0; i < AN_WINDOW_MIN; i++) {
        in.rh.v[i] = in.temp.v[i] = in.lux.v[i] = NAN;
        in.day[i] = 1;
    }
    in.start_s = T0;
    in.now_s = T0 + AN_WINDOW_MIN * 60 - 30; /* mid-way through the last minute */
    in.rh_min = in.night_rh_min = rh_min;
    in.rh_max = in.night_rh_max = rh_max;
    in.has_mist = mist_every > 0;
    in.mist_every_min = mist_every;
}

/* Sawtooth: a mist at minute phase + k*interval jumps RH to peak, which then
 * falls by drop_per_min every minute. */
static void sawtooth(double peak, double drop_per_min, size_t interval, size_t phase)
{
    for (size_t i = 0; i < AN_WINDOW_MIN; i++) {
        size_t t = i >= phase ? (i - phase) % interval : i + interval - phase;
        in.rh.v[i] = (float)(peak - drop_per_min * (double)t);
        in.temp.v[i] = 25.0f;
        in.lux.v[i] = 300.0f;
    }
}

static void test_detect(void)
{
    float v[200];
    size_t s[8], p[8], n;

    for (size_t i = 0; i < 200; i++)
        v[i] = 55.0f + (float)(i % 2); /* +/-1 noise must not count as a mist */
    CHECK(an_detect_mists(v, 200, s, p, 8) == 0);

    v[100] = 58.0f;
    v[101] = 62.0f;
    v[102] = 63.0f;
    v[103] = 61.0f;
    n = an_detect_mists(v, 200, s, p, 8);
    CHECK(n == 1);
    CHECK(n == 1 && s[0] >= 95 && s[0] <= 99 && p[0] == 102);

    /* A gap (NAN) right before the rise: the base comes from what is left. */
    v[98] = v[99] = NAN;
    n = an_detect_mists(v, 200, s, p, 8);
    CHECK(n == 1 && p[0] == 102);

    /* All NAN: nothing. */
    for (size_t i = 0; i < 200; i++)
        v[i] = NAN;
    CHECK(an_detect_mists(v, 200, s, p, 8) == 0);

    /* max is respected. */
    for (size_t i = 0; i < 200; i++)
        v[i] = (i / 25) % 2 ? 70.0f : 50.0f;
    CHECK(an_detect_mists(v, 200, s, p, 2) == 2);
}

static void test_fit(void)
{
    float v[100];
    double s = 0;

    for (size_t i = 0; i < 100; i++)
        v[i] = (float)(60.0 - 0.05 * (double)i);
    CHECK(an_fit_slope(v, 0, 99, &s) == 0 && NEAR(s, -0.05, 1e-4));
    CHECK(an_fit_slope(v, 10, 25, &s) == -1); /* too few points */
    for (size_t i = 0; i < 100; i += 2)
        v[i] = NAN; /* half missing: 50 points, still spanning 99 minutes */
    CHECK(an_fit_slope(v, 0, 99, &s) == 0 && NEAR(s, -0.05, 1e-4));
    for (size_t i = 0; i < 100; i++)
        v[i] = i < 21 ? 60.0f : NAN; /* enough points, too short a span */
    CHECK(an_fit_slope(v, 0, 99, &s) == -1);
}

static void test_ok(void)
{
    /* Gentle drying (1.2 %RH/h), mists every 240 min reaching 66: the low
     * before each mist is 61.2, well above 50, so the current routine is fine. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    an_run(&in, &out);
    CHECK(out.n_mists >= 5);
    CHECK(NEAR(out.median_peak, 66.0, 0.01));
    CHECK(NEAR(out.last_peak, 66.0, 0.01) && NEAR(out.last_rise, 0.02 * 239, 0.05));
    CHECK(NEAR(out.slope_day, -0.02, 1e-3));
    CHECK(isnan(out.slope_night) && out.n_seg_night == 0);
    CHECK(out.interval_from_profile && NEAR(out.interval_min, 240, 1e-9));
    CHECK(out.advice == AN_OK);
    CHECK(NEAR(out.rec_peak, 50 + AN_MARGIN_RH + 0.02 * 240, 0.05));
    CHECK(NEAR(out.rec_avg, out.rec_peak - 0.02 * 120, 0.05));
    CHECK(isnan(out.suggested_interval_min));
    CHECK(!out.fake);

    /* Prediction: last mist at minute 30 + 5*240 = 1230 (start = 1229);
     * now is minute 1439, so the next mist is about 30 minutes away. */
    CHECK(!isnan(out.rh_now) && out.next_mist_known);
    CHECK(out.horizon_min >= 29 && out.horizon_min <= 31);
    CHECK(NEAR(out.predicted_low, out.rh_now - 0.02 * out.horizon_min, 0.05));
    CHECK(out.minutes_to_below_min > 0);

    /* Hours: every hour has data and a recommendation within the band. */
    for (size_t h = 0; h < AN_HOURS; h++) {
        CHECK(out.hours[h].start_s == T0 + h * 3600);
        CHECK(!isnan(out.hours[h].rh) && NEAR(out.hours[h].temp, 25.0, 1e-6));
        CHECK(!isnan(out.hours[h].rh_rec) && out.hours[h].rh_rec >= 50 &&
              out.hours[h].rh_rec <= 70);
    }
}

static void test_mist_more_often(void)
{
    /* Fast drying (6 %RH/h): over 240 min RH would fall 24, so no peak inside
     * 50-70 survives; suggest (70 - 50 - margin) / 0.1 = 180 minutes. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.1, 240, 30);
    an_run(&in, &out);
    CHECK(out.advice == AN_MIST_MORE_OFTEN);
    CHECK(NEAR(out.suggested_interval_min, (70 - 50 - AN_MARGIN_RH) / 0.1, 1.0));
    CHECK(NEAR(out.rec_peak, 70, 1e-9));
    /* Mist-on-threshold: a rise of about 24 lasts 24 / 0.1 = 240 minutes. */
    CHECK(NEAR(out.threshold_every_min, 240, 5));
    /* Now (minute 1439) is 209 minutes after the last mist: RH about 45.1. */
    CHECK(out.minutes_to_below_min == 0);
    CHECK(out.predicted_low < out.rh_now);
}

static void test_aim_without_mists(void)
{
    /* Drying steadily, a schedule in the profile, but no mist ever seen:
     * recommend a peak, but don't claim the mists already reach it. */
    reset(50, 70, 240);
    for (size_t i = 0; i < AN_WINDOW_MIN; i++)
        in.rh.v[i] = (float)(69.0 - 0.01 * (double)i);
    an_run(&in, &out);
    CHECK(out.n_mists == 0 && isnan(out.median_peak));
    CHECK(out.advice == AN_AIM);
    CHECK(!isnan(out.rec_peak) && !isnan(out.rec_avg));
    CHECK(strcmp(an_advice_name(AN_AIM), "aim") == 0);
}

static void test_noise_slope_and_night_band(void)
{
    /* Lamp on for the first 12 h (drying 0.02/min with mists every 240),
     * off after. At minute 720 a mist lifts RH to 66, and through the night
     * it barely moves (0.0001 %RH/min, well under AN_FLAT_PER_MIN). Now is
     * night: that tiny slope is noise, not drying, so there is no
     * time-to-minimum (dividing by it could overflow an int32). */
    reset(50, 70, 240);
    for (size_t i = 0; i < AN_WINDOW_MIN; i++) {
        size_t t = i >= 30 ? (i - 30) % 240 : i + 210;
        in.day[i] = i < 720;
        in.rh.v[i] = i < 720 ? (float)(66.0 - 0.02 * (double)t)
                             : (float)(66.0 - 0.0001 * (double)(i - 720));
    }
    an_run(&in, &out);
    CHECK(out.n_seg_night == 1 && out.slope_night > -AN_FLAT_PER_MIN);
    CHECK(out.minutes_to_below_min == -1);
    CHECK(NEAR(out.predicted_low, out.rh_now, 1e-9));

    /* Night band: day minimum 60, night minimum 45, RH about 52 at night.
     * That is below the day minimum but not the night one, and the band
     * reported for now is the night one. */
    reset(60, 70, 240);
    in.night_rh_min = 45;
    for (size_t i = 0; i < AN_WINDOW_MIN; i++) {
        in.day[i] = i < 720;
        in.rh.v[i] = (float)(i < 720 ? 66.0 - 0.01 * (double)i : 52.0 - 0.005 * (double)(i - 720));
    }
    an_run(&in, &out);
    CHECK(NEAR(out.rh_min_now, 45, 1e-9));
    CHECK(out.rh_now > 45 && out.rh_now < 60);
    CHECK(out.minutes_to_below_min > 0); /* judged against 45, not 60 */
    for (size_t h = 12; h < AN_HOURS; h++)
        CHECK(isnan(out.hours[h].rh_rec) || out.hours[h].rh_rec >= 45);
}

static void test_raise_peak(void)
{
    /* Gentle drying but mists only reach 54: recommended peak is 56.8. */
    reset(50, 70, 240);
    sawtooth(54.0, 0.02, 240, 30);
    an_run(&in, &out);
    CHECK(out.advice == AN_RAISE_PEAK);
    CHECK(out.median_peak < out.rec_peak);
}

static void test_not_drying_and_insufficient(void)
{
    reset(50, 70, 240);
    for (size_t i = 0; i < AN_WINDOW_MIN; i++)
        in.rh.v[i] = 60.0f;
    an_run(&in, &out);
    CHECK(out.n_mists == 0 && out.advice == AN_NOT_DRYING);
    CHECK(NEAR(out.rec_peak, 50 + AN_MARGIN_RH, 1e-9));
    CHECK(NEAR(out.predicted_low, 60.0, 1e-6) && out.minutes_to_below_min == -1);
    CHECK(!out.next_mist_known && out.horizon_min == 240); /* a full interval, said so */

    /* No data at all: nothing invented. */
    reset(50, 70, 240);
    an_run(&in, &out);
    CHECK(out.advice == AN_INSUFFICIENT);
    CHECK(isnan(out.rh_now) && isnan(out.predicted_low) && isnan(out.rec_peak));
    CHECK(out.horizon_min == -1 && out.minutes_to_below_min == -1);
    for (size_t h = 0; h < AN_HOURS; h++)
        CHECK(isnan(out.hours[h].rh) && isnan(out.hours[h].rh_rec));

    /* Drying but no interval known (no profile schedule, one mist): insufficient. */
    reset(50, 70, 0);
    sawtooth(66.0, 0.02, 2000, 700);
    an_run(&in, &out);
    CHECK(out.n_mists == 1 && isnan(out.interval_min) && out.advice == AN_INSUFFICIENT);

    /* No profile schedule, but mists every 240 min: the interval is detected. */
    reset(50, 70, 0);
    sawtooth(66.0, 0.02, 240, 30);
    an_run(&in, &out);
    CHECK(!out.interval_from_profile && NEAR(out.interval_min, 240, 1e-9));
    CHECK(out.advice == AN_OK);
}

static void test_stale_fake_and_window(void)
{
    /* The last 20 minutes are missing: no current value, no prediction. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    for (size_t i = AN_WINDOW_MIN - 20; i < AN_WINDOW_MIN; i++)
        in.rh.v[i] = NAN;
    an_run(&in, &out);
    CHECK(isnan(out.rh_now) && isnan(out.predicted_low) && out.horizon_min == -1);
    CHECK(out.advice == AN_OK); /* the history is still good enough to advise */

    /* One FAKE minute marks the whole result. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    in.rh.fake[700] = 1;
    an_run(&in, &out);
    CHECK(out.fake && out.hours[11].fake && !out.hours[10].fake);

    /* A FAKE flag on a minute with no value does not count. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    in.rh.v[700] = in.temp.v[700] = in.lux.v[700] = NAN;
    in.rh.fake[700] = 1;
    an_run(&in, &out);
    CHECK(!out.fake);

    /* now before the window: nothing read, nothing invented. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    in.now_s = T0;
    an_run(&in, &out);
    CHECK(out.n_mists == 0 && out.advice == AN_INSUFFICIENT && isnan(out.hours[0].rh));

    /* Half-way through the window: later hours have no data and no recommendation. */
    reset(50, 70, 240);
    sawtooth(66.0, 0.02, 240, 30);
    in.now_s = T0 + 12 * 3600 + 600;
    an_run(&in, &out);
    CHECK(!isnan(out.hours[11].rh) && !isnan(out.hours[12].rh));
    CHECK(isnan(out.hours[13].rh) && isnan(out.hours[13].rh_rec));
}

static void test_day_night(void)
{
    /* Lamp on for the first 12 hours only. Days dry at 0.02/min, nights at
     * 0.06/min: the recommendation must use the steeper (night) rate. */
    reset(50, 70, 240);
    for (size_t i = 0; i < AN_WINDOW_MIN; i++)
        in.day[i] = i < 720;
    for (size_t i = 0; i < AN_WINDOW_MIN; i++) {
        size_t t = i >= 30 ? (i - 30) % 240 : i + 210;
        in.rh.v[i] = (float)(66.0 - (i < 720 ? 0.02 : 0.06) * (double)t);
    }
    an_run(&in, &out);
    CHECK(out.n_seg_day >= 1 && out.n_seg_night >= 1);
    CHECK(NEAR(out.slope_day, -0.02, 2e-3) && NEAR(out.slope_night, -0.06, 2e-3));
    CHECK(NEAR(out.rec_peak, 50 + AN_MARGIN_RH + 0.06 * 240, 0.5));
    CHECK(out.hours[3].day && !out.hours[20].day);
}

int main(void)
{
    test_detect();
    test_fit();
    test_ok();
    test_mist_more_often();
    test_raise_peak();
    test_aim_without_mists();
    test_noise_slope_and_night_band();
    test_not_drying_and_insufficient();
    test_stale_fake_and_window();
    test_day_night();
    if (failures) {
        fprintf(stderr, "test_analysis: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_analysis: all passed\n");
    return 0;
}
