/* Humidity analysis: mist detection, dry-down fits, recommendation. See analysis.h. */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "analysis.h"

const char *an_advice_name(enum an_advice a)
{
    switch (a) {
    case AN_OK:              return "ok";
    case AN_RAISE_PEAK:      return "raise_peak";
    case AN_MIST_MORE_OFTEN: return "mist_more_often";
    case AN_NOT_DRYING:      return "not_drying";
    case AN_AIM:             return "aim";
    case AN_INSUFFICIENT:    break;
    }
    return "insufficient_data";
}

static int good(float x)
{
    return !isnan(x) && !isinf(x);
}

static int cmp_double(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* Median of a[0..n), sorting a in place. NAN if n == 0. */
static double median(double *a, size_t n)
{
    if (n == 0)
        return NAN;
    qsort(a, n, sizeof(*a), cmp_double);
    return n % 2 ? a[n / 2] : (a[n / 2 - 1] + a[n / 2]) / 2.0;
}

size_t an_detect_mists(const float *v, size_t n, size_t *starts, size_t *peaks, size_t max)
{
    size_t found = 0, next_ok = 0;

    for (size_t i = 1; i < n && found < max; i++) {
        size_t base = SIZE_MAX, from = i > AN_LOOKBACK_MIN ? i - AN_LOOKBACK_MIN : 0;
        size_t peak = i, end;

        if (i < next_ok || !good(v[i]))
            continue;
        for (size_t j = from; j < i; j++)
            if (good(v[j]) && (base == SIZE_MAX || v[j] < v[base]))
                base = j;
        if (base == SIZE_MAX || v[i] - v[base] < AN_RISE_MIN)
            continue;
        end = i + AN_PEAK_WIN_MIN < n ? i + AN_PEAK_WIN_MIN : n - 1;
        for (size_t j = i; j <= end; j++)
            if (good(v[j]) && v[j] > v[peak])
                peak = j;
        starts[found] = base;
        peaks[found] = peak;
        found++;
        next_ok = base + AN_REFRACTORY_MIN > peak + 1 ? base + AN_REFRACTORY_MIN : peak + 1;
    }
    return found;
}

int an_fit_slope(const float *v, size_t from, size_t to, double *slope)
{
    double sx = 0, sy = 0, sxx = 0, sxy = 0, den;
    size_t n = 0, first = SIZE_MAX, last = 0;

    for (size_t i = from; i <= to; i++) {
        double x, y;
        if (!good(v[i]))
            continue;
        x = (double)(i - from);
        y = v[i];
        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
        if (first == SIZE_MAX)
            first = i;
        last = i;
        n++;
    }
    if (n < AN_SEG_MIN_POINTS || last - first < AN_SEG_MIN_SPAN)
        return -1;
    den = (double)n * sxx - sx * sx;
    if (den <= 0)
        return -1;
    *slope = ((double)n * sxy - sx * sy) / den;
    return 0;
}

/* Fits every dry-down and fills the day/night slopes. A dry-down runs from
 * AN_SETTLE_MIN after a mist's peak to just before the next mist starts;
 * the stretch before the first mist counts too (it is the end of a
 * dry-down that started before the window), and with no mists at all the
 * whole window is one. */
static void fit_segments(const struct an_input *in, size_t n, const size_t *starts,
                         const size_t *peaks, size_t n_mists, struct an_result *out)
{
    double day[AN_MAX_SEGS], night[AN_MAX_SEGS];
    size_t nd = 0, nn = 0;

    for (size_t k = 0; k <= n_mists; k++) {
        size_t from = k == 0 ? 0 : peaks[k - 1] + AN_SETTLE_MIN;
        size_t to = k < n_mists ? (starts[k] > 0 ? starts[k] - 1 : 0) : n - 1;
        size_t lit = 0, total = 0;
        double s;

        if (n == 0 || from >= n || to <= from || an_fit_slope(in->rh.v, from, to, &s) != 0)
            continue;
        for (size_t i = from; i <= to; i++) {
            lit += in->day[i];
            total++;
        }
        if (lit * 2 >= total)
            day[nd++] = s;
        else
            night[nn++] = s;
    }
    out->n_seg_day = nd;
    out->n_seg_night = nn;
    out->slope_day = median(day, nd);
    out->slope_night = median(night, nn);
}

/* The steeper (more negative) of two slopes, ignoring unknown ones. */
static double steeper(double a, double b)
{
    if (isnan(a))
        return b;
    if (isnan(b))
        return a;
    return a < b ? a : b;
}

static void recommend(const struct an_input *in, struct an_result *out)
{
    double s = steeper(out->slope_day, out->slope_night), drop;

    if (isnan(s) || isnan(out->interval_min)) {
        out->advice = AN_INSUFFICIENT;
        return;
    }
    if (s > -AN_FLAT_PER_MIN) {
        out->advice = AN_NOT_DRYING;
        out->rec_peak = out->rec_avg = in->rh_min + AN_MARGIN_RH;
        return;
    }
    if (!isnan(out->median_rise))
        out->threshold_every_min = out->median_rise / -s;
    drop = -s * out->interval_min;
    out->rec_peak = in->rh_min + AN_MARGIN_RH + drop;
    if (out->rec_peak > in->rh_max) {
        double iv = (in->rh_max - in->rh_min - AN_MARGIN_RH) / -s;
        out->advice = AN_MIST_MORE_OFTEN;
        out->suggested_interval_min = iv < AN_MIN_INTERVAL ? AN_MIN_INTERVAL : iv;
        out->rec_peak = in->rh_max;
        out->rec_avg = in->rh_max - -s * out->suggested_interval_min / 2.0;
        return;
    }
    out->rec_avg = out->rec_peak - drop / 2.0;
    /* "ok" claims the mists already reach the peak: only with mists measured. */
    if (isnan(out->median_peak))
        out->advice = AN_AIM;
    else
        out->advice = out->median_peak < out->rec_peak - 1.0 ? AN_RAISE_PEAK : AN_OK;
}

/* RH a minute at index i "should" read: the recommended peak decaying at
 * the fitted rate since the peak of the last mist at or before i, never
 * below that minute's band minimum. Without a mist to anchor to, the cycle
 * average. */
static double rec_at(const struct an_input *in, const struct an_result *out, size_t i,
                     const size_t *peaks, size_t n_mists)
{
    double s = in->day[i] ? out->slope_day : out->slope_night;
    double floor_rh = in->day[i] ? in->rh_min : in->night_rh_min;
    size_t k = n_mists;

    if (out->advice == AN_INSUFFICIENT)
        return NAN;
    if (isnan(s))
        s = steeper(out->slope_day, out->slope_night);
    while (k > 0 && peaks[k - 1] > i)
        k--;
    if (k == 0 || out->advice == AN_NOT_DRYING || isnan(s) || s >= 0)
        return out->rec_avg;
    double r = out->rec_peak + s * (double)(i - peaks[k - 1]);
    return r < floor_rh ? floor_rh : r;
}

static void hourly(const struct an_input *in, size_t n, const size_t *peaks, size_t n_mists,
                   struct an_result *out)
{
    for (size_t h = 0; h < AN_HOURS; h++) {
        struct an_hour *o = &out->hours[h];
        const struct an_series *ser[3] = {&in->rh, &in->temp, &in->lux};
        double *dst[3] = {&o->rh, &o->temp, &o->lux};
        size_t lo = h * 60, mid = lo + 30;

        o->start_s = in->start_s + (uint32_t)(h * 3600);
        o->day = in->day[mid];
        o->fake = 0;
        for (int m = 0; m < 3; m++) {
            double sum = 0;
            size_t cnt = 0;
            for (size_t i = lo; i < lo + 60 && i < n; i++) {
                if (!good(ser[m]->v[i]))
                    continue;
                sum += ser[m]->v[i];
                cnt++;
                o->fake |= ser[m]->fake[i];
            }
            *dst[m] = cnt ? sum / (double)cnt : NAN;
        }
        o->rh_rec = lo < n ? rec_at(in, out, mid < n ? mid : n - 1, peaks, n_mists) : NAN;
    }
}

static void predict(const struct an_input *in, size_t n, const size_t *starts, size_t n_mists,
                    struct an_result *out)
{
    double s, rh_min;
    uint32_t horizon_s;

    for (size_t i = n; i > 0; i--) {
        if (!good(in->rh.v[i - 1]))
            continue;
        uint32_t t = in->start_s + (uint32_t)(i - 1) * 60;
        if (in->now_s - t <= AN_STALE_MIN * 60u) {
            out->rh_now = in->rh.v[i - 1];
            out->rh_now_s = t;
        }
        break;
    }
    if (n == 0 || isnan(out->rh_now) || out->advice == AN_INSUFFICIENT)
        return;
    s = in->day[n - 1] ? out->slope_day : out->slope_night;
    if (isnan(s))
        s = steeper(out->slope_day, out->slope_night);
    rh_min = in->day[n - 1] ? in->rh_min : in->night_rh_min;
    out->rh_min_now = rh_min;

    /* Next mist: the last detected one plus whole intervals (a mist missed
     * by a data gap still happened on the keeper's schedule). Without a
     * detected mist, assume a full interval from now and say so. */
    if (n_mists > 0) {
        uint64_t next = (uint64_t)in->start_s + (uint64_t)starts[n_mists - 1] * 60;
        uint64_t step = (uint64_t)(out->interval_min * 60.0);
        if (step == 0)
            return;
        while (next <= in->now_s)
            next += step;
        horizon_s = (uint32_t)(next - in->now_s);
        out->next_mist_known = 1;
    } else {
        horizon_s = (uint32_t)(out->interval_min * 60.0);
    }
    out->horizon_min = (int32_t)(horizon_s / 60);
    /* A slope flatter than AN_FLAT_PER_MIN is fitting noise, not drying (and
     * dividing by it could overflow the int32 below). */
    if (s > -AN_FLAT_PER_MIN) {
        out->predicted_low = out->rh_now;
        out->minutes_to_below_min = out->rh_now < rh_min ? 0 : -1;
        return;
    }
    out->predicted_low = out->rh_now + s * (double)out->horizon_min;
    if (out->rh_now <= rh_min) {
        out->minutes_to_below_min = 0;
    } else {
        double m = (out->rh_now - rh_min) / -s;
        out->minutes_to_below_min = m > (double)INT32_MAX ? INT32_MAX : (int32_t)m;
    }
}

void an_run(const struct an_input *in, struct an_result *out)
{
    size_t starts[AN_MAX_MISTS], peaks[AN_MAX_MISTS];
    double rises[AN_MAX_MISTS], tops[AN_MAX_MISTS];
    size_t n = 0;

    memset(out, 0, sizeof(*out));
    out->median_rise = out->median_peak = out->last_rise = out->last_peak = NAN;
    out->slope_day = out->slope_night = NAN;
    out->interval_min = out->rh_now = out->rh_min_now = NAN;
    out->rec_peak = out->rec_avg = out->suggested_interval_min = NAN;
    out->threshold_every_min = out->predicted_low = NAN;
    out->horizon_min = out->minutes_to_below_min = -1;

    if (in->now_s > in->start_s) {
        uint32_t m = (in->now_s - in->start_s) / 60;
        n = m < AN_WINDOW_MIN ? m : AN_WINDOW_MIN;
    }
    for (size_t i = 0; i < n; i++)
        if ((good(in->rh.v[i]) && in->rh.fake[i]) || (good(in->temp.v[i]) && in->temp.fake[i]) ||
            (good(in->lux.v[i]) && in->lux.fake[i]))
            out->fake = 1;

    out->n_mists = an_detect_mists(in->rh.v, n, starts, peaks, AN_MAX_MISTS);
    for (size_t k = 0; k < out->n_mists; k++) {
        rises[k] = in->rh.v[peaks[k]] - in->rh.v[starts[k]];
        tops[k] = in->rh.v[peaks[k]];
    }
    if (out->n_mists > 0) {
        out->last_mist_s = in->start_s + (uint32_t)starts[out->n_mists - 1] * 60;
        out->last_rise = rises[out->n_mists - 1];
        out->last_peak = tops[out->n_mists - 1];
    }
    out->median_rise = median(rises, out->n_mists);
    out->median_peak = median(tops, out->n_mists);

    if (in->has_mist && in->mist_every_min > 0) {
        out->interval_min = in->mist_every_min;
        out->interval_from_profile = 1;
    } else if (out->n_mists >= 2) {
        double gaps[AN_MAX_MISTS];
        for (size_t k = 1; k < out->n_mists; k++)
            gaps[k - 1] = (double)(starts[k] - starts[k - 1]);
        out->interval_min = median(gaps, out->n_mists - 1);
    }

    fit_segments(in, n, starts, peaks, out->n_mists, out);
    recommend(in, out);
    predict(in, n, starts, out->n_mists, out);
    hourly(in, n, peaks, out->n_mists, out);
}
