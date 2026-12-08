#ifndef CS370_PROFILE_H
#define CS370_PROFILE_H

#include <stddef.h>
#include <stdint.h>

/*
 * A profile: the facts about one tank and its room that the analysis needs
 * and the sensors cannot measure (docs/design/09-profiles.md). The web GUI
 * writes it; this validator is the authority on what is acceptable, so the
 * analysis never sees a value this file did not check.
 *
 * On disk: <profiles_dir>/<name>.profile, plain "key=value" lines, at most
 * PROFILE_MAX_BYTES. The first real line is "format=1". Blank lines and
 * lines starting with '#' are ignored. Keys may not repeat; unknown keys,
 * a missing '=', CR characters, NUL bytes and malformed values are errors
 * (a typo must not silently become "not set"). A value is everything after
 * the first '=' with no trimming. <profiles_dir>/active names the profile
 * in use.
 *
 * Numbers with units are fixed point x10 (degC and %RH, like struct
 * cs370_record): "55.5" is 555, and one decimal place is the most allowed.
 * Free text is valid UTF-8 with no control characters.
 *
 * Optional groups are all-or-nothing: night_* (4 keys), ac_* (2 keys),
 * lamp_* (2 keys), mist_* (2 keys). An absent group means "not provided",
 * never zero.
 */

#define PROFILE_MAX_BYTES    4096
#define PROFILE_NAME_MAX     32
#define PROFILE_LOCATION_MAX 64
#define PROFILE_NOTES_MAX    200
#define PROFILE_ERR_MAX      160 /* a good size for the err buffers below */

enum profile_sunlight {
    PROFILE_SUNLIGHT_UNKNOWN = 0, /* key absent */
    PROFILE_SUNLIGHT_NONE,
    PROFILE_SUNLIGHT_INDIRECT,
    PROFILE_SUNLIGHT_DIRECT,
};

struct profile {
    char name[PROFILE_NAME_MAX + 1];            /* [A-Za-z0-9_-]{1,32}; also the file stem */
    char species_preset[PROFILE_NAME_MAX + 1];  /* "custom" or [a-z0-9_-]{1,32} */
    char location_label[PROFILE_LOCATION_MAX + 1]; /* free text, display only */
    char notes[PROFILE_NOTES_MAX + 1];             /* free text, display only */

    int16_t rh_min, rh_max;     /* target %RH x10, day; 0 <= min < max <= 1000 */
    int16_t temp_min, temp_max; /* target degC x10, day; 0 <= min < max <= 500 */

    int has_night;              /* night_* given (all four) */
    int16_t night_rh_min, night_rh_max, night_temp_min, night_temp_max; /* same bounds */

    int has_ac;                 /* ac_* given (both) */
    int16_t ac_setpoint_c;      /* room AC setpoint degC x10; 100..350 */
    int16_t ac_range_c;         /* room swing around it, +/- degC x10; 0..100 */

    enum profile_sunlight sunlight;

    int has_lamp;               /* lamp_* given (both) */
    uint8_t lamp_on_hour, lamp_off_hour; /* local hour 0..23, on != off */

    int has_mist;               /* mist_* given (both); the keeper's humidifier schedule */
    uint16_t mist_every_min;    /* minutes between mist starts, 10..1440 */
    uint16_t mist_run_s;        /* seconds each mist runs, 1..3600, < the interval */
};

/* Checks every field of p (the same rules the parser applies). 0 if valid;
 * -1 with a one-line reason in err (may be NULL). */
int profile_validate(const struct profile *p, char *err, size_t err_len);

/* Parses text (len bytes, need not be NUL terminated) into *out, which is
 * zeroed first. 0 on success. -1 on any error, with a reason in err such as
 * "line 7: rh_max must be a number with at most one decimal"; *out is then
 * not meaningful. err may be NULL. */
int profile_parse(const char *text, size_t len, struct profile *out, char *err, size_t err_len);

/* Writes p in the canonical key order, "format=1" first, after validating
 * it. Returns the byte count (not including a NUL, which is also written
 * when it fits), or -1 with a reason in err if p is invalid or buf is too
 * small. Parsing the result gives back an identical profile. */
int profile_serialize(const struct profile *p, char *buf, size_t buf_len, char *err,
                      size_t err_len);

/* True if name is a legal profile name ([A-Za-z0-9_-]{1,32}). It is the
 * only thing that ever becomes part of a path, so "../x" cannot get out. */
int profile_name_ok(const char *name);

/* Loads <dir>/<name>.profile. 0 on success. -1 on error with a reason in
 * err and errno set (ENOENT if there is no such profile, EINVAL if the
 * file is invalid or its name= line does not match <name>, EFBIG if over
 * PROFILE_MAX_BYTES). */
int profile_load(const char *dir, const char *name, struct profile *out, char *err,
                 size_t err_len);

/* Reads <dir>/active into name (at least PROFILE_NAME_MAX + 1 bytes).
 * Returns 0 and fills name; 1 if there is no active file (nothing chosen
 * yet); -1 on error or if the file does not hold a legal name. */
int profile_active_name(const char *dir, char *name, size_t name_len);

#endif
