#ifndef CS370_ANALYSIS_H
#define CS370_ANALYSIS_H

#include <stddef.h>
#include <stdint.h>

/*
 * Humidity analysis (docs/design/10-analysis.md). Pure functions: no I/O,
 * no clock, no time zone. The daemon (main.c) reads the rollup's per-minute
 * rows and the active profile, fills struct an_input, calls an_run() and
 * writes the result as analysis.json for the dashboard.
 *
 * What it does, in one paragraph: it finds the keeper's mists in the RH
 * series (a rise of AN_RISE_MIN %RH within AN_LOOKBACK_MIN minutes), fits a
 * straight line to each dry-down between mists (least squares, %RH per
 * minute), takes the median slope for lamp-on and lamp-off separately, and
 * from the steeper of the two works out how high RH has to be right after a
 * mist for the low point before the next mist to stay at or above the
 * profile's minimum (plus AN_MARGIN_RH for the DHT11's accuracy). If that
 * peak would exceed the profile's maximum it suggests a shorter interval
 * instead. It also predicts the low point before the next mist from the
 * current reading.
 *
 * ADVISORY ONLY. Nothing here controls the humidifier; the keeper does.
 * A linear fit is a deliberate narrow claim (an exponential approach to
 * room humidity would fit long dry-downs better); see the design page.
 */

#define AN_WINDOW_MIN 1440 /* minutes analysed: the 24 hours ending at the current hour */
#define AN_HOURS      24
#define AN_MAX_MISTS  96   /* more than one every 15 min is not a schedule */
#define AN_MAX_SEGS   (AN_MAX_MISTS + 1)

/* Judgment calls, not derived constants (each is discussed in the design page). */
#define AN_RISE_MIN       3.0  /* %RH: a DHT11 reads in 1 %RH steps with about +/-1 noise */
#define AN_LOOKBACK_MIN   5    /* minutes the rise must happen within */
#define AN_PEAK_WIN_MIN   15   /* minutes after the rise to look for the peak */
#define AN_REFRACTORY_MIN 20   /* a new mist can't start this soon after the last one */
#define AN_SETTLE_MIN     3    /* minutes after the peak skipped before fitting */
#define AN_SEG_MIN_POINTS 20   /* good minutes a dry-down needs to be fitted */
#define AN_SEG_MIN_SPAN   30   /* and the minutes it must span */
#define AN_MARGIN_RH      2.0  /* %RH kept above the profile minimum */
#define AN_FLAT_PER_MIN   (0.05 / 60.0) /* falling slower than 0.05 %RH/h is "not drying" */
#define AN_STALE_MIN      10   /* the latest RH minute must be this recent to predict from */
/* Minutes; never suggest misting more often than this. A dry-down can only be
 * fitted if it spans peak window + settle + AN_SEG_MIN_SPAN after a mist, so a
 * shorter interval could never be analysed (profile.c's MIST_EVERY_MIN matches). */
#define AN_MIN_INTERVAL 60.0

/* One metric over the window, one entry per minute, oldest first.
 * v[i] is NAN when the minute had no good sample. */
struct an_series {
    float v[AN_WINDOW_MIN];
    uint8_t fake[AN_WINDOW_MIN]; /* the minute's row counted FAKE samples */
};

struct an_input {
    uint32_t start_s;            /* unix seconds of minute 0, a multiple of 3600 */
    uint32_t now_s;              /* now; minutes at or after it are ignored */
    struct an_series rh, temp, lux;
    uint8_t day[AN_WINDOW_MIN];  /* 1 if the lamp is scheduled on (all 1 without a lamp schedule) */
    double rh_min, rh_max;       /* the profile's day target, %RH */
    double night_rh_min, night_rh_max; /* lamp-off target (= day if the profile has none) */
    int has_mist;                /* the profile gives the keeper's schedule */
    double mist_every_min;
};

enum an_advice {
    AN_INSUFFICIENT = 0, /* not enough dry-down data, or no interval known */
    AN_OK,               /* the current mists already reach the recommended peak */
    AN_RAISE_PEAK,       /* mist longer/harder: peaks fall short of the recommendation */
    AN_MIST_MORE_OFTEN,  /* no peak within the band lasts a whole interval */
    AN_NOT_DRYING,       /* RH is not falling between mists */
    AN_AIM,              /* a recommendation, but no mists seen to compare it with */
};

const char *an_advice_name(enum an_advice a);

struct an_hour {
    uint32_t start_s;
    int day;                     /* lamp scheduled on at the hour's midpoint */
    double rh, temp, lux;        /* mean of the good minutes, NAN if none */
    int fake;
    double rh_rec;               /* recommended RH for this hour, NAN if unknown */
};

struct an_result {
    int fake;                    /* any minute used came from FAKE data */

    size_t n_mists;
    uint32_t last_mist_s;        /* 0 if none detected */
    double last_rise, last_peak; /* that mist's own rise and peak, NAN if none */
    double median_rise, median_peak; /* NAN if no mists */

    size_t n_seg_day, n_seg_night;
    double slope_day, slope_night;   /* %RH per minute (negative = drying), NAN if unknown */

    double interval_min;         /* NAN if unknown */
    int interval_from_profile;

    double rh_now;               /* latest good RH, NAN if none within AN_STALE_MIN */
    double rh_min_now;           /* the band minimum for now (night band when the lamp is off) */
    uint32_t rh_now_s;

    enum an_advice advice;
    double rec_peak, rec_avg;    /* recommended RH right after a mist, and over a cycle */
    double suggested_interval_min; /* only for AN_MIST_MORE_OFTEN, else NAN */
    double threshold_every_min;  /* "mist when RH < min" would fire about this often, NAN if unknown */

    double predicted_low;        /* RH just before the next mist, NAN if no prediction */
    int32_t horizon_min;         /* minutes ahead predicted_low is for, -1 if none */
    int next_mist_known;         /* horizon is to a scheduled mist, not a full interval guess */
    int32_t minutes_to_below_min; /* 0 if already below, -1 if not falling or unknown */

    struct an_hour hours[AN_HOURS];
};

/* Mist events in v[0..n). Fills starts[] (the minute the rise began) and
 * peaks[] (the highest minute within AN_PEAK_WIN_MIN after), at most max.
 * Returns how many. NAN minutes are skipped. */
size_t an_detect_mists(const float *v, size_t n, size_t *starts, size_t *peaks, size_t max);

/* Least-squares slope (per minute) of the good minutes of v[from..to].
 * 0 and *slope set if at least AN_SEG_MIN_POINTS good minutes spanning at
 * least AN_SEG_MIN_SPAN minutes; -1 otherwise. */
int an_fit_slope(const float *v, size_t from, size_t to, double *slope);

/* Runs the whole analysis. Always fills *out (NAN/-1/0 where unknown). */
void an_run(const struct an_input *in, struct an_result *out);

#endif
