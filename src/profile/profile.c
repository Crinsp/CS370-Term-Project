/* Profile parse/validate/serialize/load. See profile.h. */
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include "profile.h"

#define RH_MAX_X10     1000
#define TEMP_MAX_X10   500
#define AC_SET_MIN_X10 100
#define AC_SET_MAX_X10 350
#define AC_RANGE_MAX_X10 100
#define MIST_EVERY_MIN 60 /* src/analysis/analysis.h AN_MIN_INTERVAL */
#define MIST_EVERY_MAX 1440
#define MIST_RUN_MAX 3600

enum key {
    K_FORMAT, K_NAME, K_SPECIES, K_LOCATION, K_NOTES,
    K_RH_MIN, K_RH_MAX, K_TEMP_MIN, K_TEMP_MAX,
    K_NIGHT_RH_MIN, K_NIGHT_RH_MAX, K_NIGHT_TEMP_MIN, K_NIGHT_TEMP_MAX,
    K_AC_SET, K_AC_RANGE, K_SUNLIGHT, K_LAMP_ON, K_LAMP_OFF,
    K_MIST_EVERY, K_MIST_RUN,
    K_COUNT
};

static const char *const key_names[K_COUNT] = {
    [K_FORMAT] = "format", [K_NAME] = "name", [K_SPECIES] = "species_preset",
    [K_LOCATION] = "location_label", [K_NOTES] = "notes",
    [K_RH_MIN] = "target_rh_min", [K_RH_MAX] = "target_rh_max",
    [K_TEMP_MIN] = "target_temp_min", [K_TEMP_MAX] = "target_temp_max",
    [K_NIGHT_RH_MIN] = "night_rh_min", [K_NIGHT_RH_MAX] = "night_rh_max",
    [K_NIGHT_TEMP_MIN] = "night_temp_min", [K_NIGHT_TEMP_MAX] = "night_temp_max",
    [K_AC_SET] = "ac_setpoint_c", [K_AC_RANGE] = "ac_range_c", [K_SUNLIGHT] = "sunlight",
    [K_LAMP_ON] = "lamp_on_hour", [K_LAMP_OFF] = "lamp_off_hour",
    [K_MIST_EVERY] = "mist_every_min", [K_MIST_RUN] = "mist_run_s",
};

static const char *const sunlight_names[] = {
    [PROFILE_SUNLIGHT_NONE] = "none",
    [PROFILE_SUNLIGHT_INDIRECT] = "indirect",
    [PROFILE_SUNLIGHT_DIRECT] = "direct",
};

static void set_err(char *err, size_t len, const char *fmt, ...)
{
    va_list ap;

    if (!err || len == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, len, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------- text rules */

/* Valid UTF-8, no control characters (C0, DEL, C1 are all refused), no
 * overlong forms, no surrogates, nothing above U+10FFFF. */
static int text_ok(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;

    while (*p) {
        unsigned c = *p, cp;
        int extra;

        if (c < 0x20 || c == 0x7f)
            return 0;
        if (c < 0x80) {
            p++;
            continue;
        }
        if (c >= 0xc2 && c <= 0xdf) {
            extra = 1;
            cp = c & 0x1f;
        } else if (c >= 0xe0 && c <= 0xef) {
            extra = 2;
            cp = c & 0x0f;
        } else if (c >= 0xf0 && c <= 0xf4) {
            extra = 3;
            cp = c & 0x07;
        } else {
            return 0;
        }
        for (int i = 1; i <= extra; i++) {
            if ((p[i] & 0xc0) != 0x80)
                return 0;
            cp = (cp << 6) | (p[i] & 0x3f);
        }
        if ((extra == 2 && cp < 0x800) || (extra == 3 && cp < 0x10000) || cp > 0x10ffff ||
            (cp >= 0xd800 && cp <= 0xdfff) || (cp >= 0x80 && cp <= 0x9f))
            return 0;
        p += extra + 1;
    }
    return 1;
}

static int id_ok(const char *s, int allow_upper)
{
    size_t n = strlen(s);

    if (n < 1 || n > PROFILE_NAME_MAX)
        return 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' ||
              (allow_upper && c >= 'A' && c <= 'Z')))
            return 0;
    }
    return 1;
}

int profile_name_ok(const char *name)
{
    return id_ok(name, 1);
}

/* "55.5" -> 555. Optional leading '-', 1 to 4 integer digits, optionally '.'
 * and exactly one digit. Nothing else (no '+', spaces, exponent, "5.", ".5"). */
static int parse_x10(const char *s, int *out)
{
    int neg = 0, whole = 0, frac = 0, digits = 0;

    if (*s == '-') {
        neg = 1;
        s++;
    }
    for (; *s >= '0' && *s <= '9'; s++) {
        if (++digits > 4)
            return -1;
        whole = whole * 10 + (*s - '0');
    }
    if (digits == 0)
        return -1;
    if (*s == '.') {
        s++;
        if (*s < '0' || *s > '9')
            return -1;
        frac = *s++ - '0';
    }
    if (*s != '\0')
        return -1;
    *out = (neg ? -1 : 1) * (whole * 10 + frac);
    return 0;
}

static int parse_hour(const char *s, int *out)
{
    if (s[0] < '0' || s[0] > '9')
        return -1;
    if (s[1] == '\0') {
        *out = s[0] - '0';
        return 0;
    }
    if (s[1] < '0' || s[1] > '9' || s[2] != '\0' || s[0] == '0')
        return -1;
    *out = (s[0] - '0') * 10 + (s[1] - '0');
    return 0;
}

/* "240" -> 240. 1 to 4 digits, no sign, no leading zero, nothing else. */
static int parse_uint4(const char *s, int *out)
{
    int v = 0, digits = 0;

    if (s[0] == '0' && s[1] != '\0')
        return -1;
    for (; *s >= '0' && *s <= '9'; s++) {
        if (++digits > 4)
            return -1;
        v = v * 10 + (*s - '0');
    }
    if (digits == 0 || *s != '\0')
        return -1;
    *out = v;
    return 0;
}

static int fmt_x10(char *buf, size_t len, int v)
{
    return snprintf(buf, len, "%s%d.%d", v < 0 ? "-" : "", (v < 0 ? -v : v) / 10,
                    (v < 0 ? -v : v) % 10);
}

/* ------------------------------------------------------------- validation */

static int range_ok(int lo, int hi, int max, const char *what, char *err, size_t el)
{
    if (lo < 0 || hi > max || lo >= hi) {
        set_err(err, el, "%s must satisfy 0 <= min < max <= %d.%d", what, max / 10, max % 10);
        return 0;
    }
    return 1;
}

int profile_validate(const struct profile *p, char *err, size_t el)
{
    if (!profile_name_ok(p->name)) {
        set_err(err, el, "name must be 1-%d characters of A-Z a-z 0-9 _ -", PROFILE_NAME_MAX);
        return -1;
    }
    if (strcmp(p->species_preset, "custom") != 0 && !id_ok(p->species_preset, 0)) {
        set_err(err, el, "species_preset must be \"custom\" or 1-%d characters of a-z 0-9 _ -",
                PROFILE_NAME_MAX);
        return -1;
    }
    if (strlen(p->location_label) > PROFILE_LOCATION_MAX || !text_ok(p->location_label)) {
        set_err(err, el, "location_label must be valid UTF-8 text, at most %d bytes",
                PROFILE_LOCATION_MAX);
        return -1;
    }
    if (strlen(p->notes) > PROFILE_NOTES_MAX || !text_ok(p->notes)) {
        set_err(err, el, "notes must be valid UTF-8 text, at most %d bytes", PROFILE_NOTES_MAX);
        return -1;
    }
    if (!range_ok(p->rh_min, p->rh_max, RH_MAX_X10, "target_rh", err, el) ||
        !range_ok(p->temp_min, p->temp_max, TEMP_MAX_X10, "target_temp", err, el))
        return -1;
    if (p->has_night &&
        (!range_ok(p->night_rh_min, p->night_rh_max, RH_MAX_X10, "night_rh", err, el) ||
         !range_ok(p->night_temp_min, p->night_temp_max, TEMP_MAX_X10, "night_temp", err, el)))
        return -1;
    if (p->has_ac) {
        if (p->ac_setpoint_c < AC_SET_MIN_X10 || p->ac_setpoint_c > AC_SET_MAX_X10) {
            set_err(err, el, "ac_setpoint_c must be 10.0 to 35.0");
            return -1;
        }
        if (p->ac_range_c < 0 || p->ac_range_c > AC_RANGE_MAX_X10) {
            set_err(err, el, "ac_range_c must be 0.0 to 10.0");
            return -1;
        }
    }
    if ((unsigned)p->sunlight > PROFILE_SUNLIGHT_DIRECT) {
        set_err(err, el, "sunlight is not a known value");
        return -1;
    }
    if (p->has_lamp && (p->lamp_on_hour > 23 || p->lamp_off_hour > 23 ||
                        p->lamp_on_hour == p->lamp_off_hour)) {
        set_err(err, el, "lamp_on_hour and lamp_off_hour must be different hours 0 to 23");
        return -1;
    }
    if (p->has_mist && (p->mist_every_min < MIST_EVERY_MIN || p->mist_every_min > MIST_EVERY_MAX ||
                        p->mist_run_s < 1 || p->mist_run_s > MIST_RUN_MAX ||
                        (int)p->mist_run_s >= (int)p->mist_every_min * 60)) {
        set_err(err, el, "mist_every_min must be %d to %d and mist_run_s 1 to %d, shorter than "
                "the interval", MIST_EVERY_MIN, MIST_EVERY_MAX, MIST_RUN_MAX);
        return -1;
    }
    return 0;
}

/* ---------------------------------------------------------------- parsing */

#define BAD(...)                                     \
    do {                                             \
        set_err(err, el, __VA_ARGS__);               \
        return -1;                                   \
    } while (0)

/* Copies a free-text value, checking length and content up front so the
 * message can name the key and line. */
static int take_text(char *dst, size_t cap, const char *val)
{
    if (strlen(val) > cap || !text_ok(val))
        return -1;
    strcpy(dst, val);
    return 0;
}

static int set_x10(int16_t *dst, const char *val, int lo, int hi)
{
    int v;

    if (parse_x10(val, &v) != 0 || v < lo || v > hi)
        return -1;
    *dst = (int16_t)v;
    return 0;
}

static int apply(struct profile *p, int k, const char *val, int line, char *err, size_t el)
{
    int h;

    switch (k) {
    case K_NAME:
        if (!profile_name_ok(val))
            BAD("line %d: name must be 1-%d characters of A-Z a-z 0-9 _ -", line, PROFILE_NAME_MAX);
        strcpy(p->name, val);
        break;
    case K_SPECIES:
        if (strcmp(val, "custom") != 0 && !id_ok(val, 0))
            BAD("line %d: species_preset must be \"custom\" or 1-%d characters of a-z 0-9 _ -",
                line, PROFILE_NAME_MAX);
        strcpy(p->species_preset, val);
        break;
    case K_LOCATION:
        if (take_text(p->location_label, PROFILE_LOCATION_MAX, val) != 0)
            BAD("line %d: location_label must be valid UTF-8 text, at most %d bytes", line,
                PROFILE_LOCATION_MAX);
        break;
    case K_NOTES:
        if (take_text(p->notes, PROFILE_NOTES_MAX, val) != 0)
            BAD("line %d: notes must be valid UTF-8 text, at most %d bytes", line,
                PROFILE_NOTES_MAX);
        break;
    case K_RH_MIN: case K_RH_MAX: case K_NIGHT_RH_MIN: case K_NIGHT_RH_MAX: {
        int16_t *dst = k == K_RH_MIN ? &p->rh_min : k == K_RH_MAX ? &p->rh_max
                     : k == K_NIGHT_RH_MIN ? &p->night_rh_min : &p->night_rh_max;
        if (set_x10(dst, val, 0, RH_MAX_X10) != 0)
            BAD("line %d: %s must be a number 0 to 100 with at most one decimal", line,
                key_names[k]);
        break;
    }
    case K_TEMP_MIN: case K_TEMP_MAX: case K_NIGHT_TEMP_MIN: case K_NIGHT_TEMP_MAX: {
        int16_t *dst = k == K_TEMP_MIN ? &p->temp_min : k == K_TEMP_MAX ? &p->temp_max
                     : k == K_NIGHT_TEMP_MIN ? &p->night_temp_min : &p->night_temp_max;
        if (set_x10(dst, val, 0, TEMP_MAX_X10) != 0)
            BAD("line %d: %s must be a number 0 to 50 with at most one decimal", line,
                key_names[k]);
        break;
    }
    case K_AC_SET:
        if (set_x10(&p->ac_setpoint_c, val, AC_SET_MIN_X10, AC_SET_MAX_X10) != 0)
            BAD("line %d: ac_setpoint_c must be a number 10 to 35 with at most one decimal", line);
        break;
    case K_AC_RANGE:
        if (set_x10(&p->ac_range_c, val, 0, AC_RANGE_MAX_X10) != 0)
            BAD("line %d: ac_range_c must be a number 0 to 10 with at most one decimal", line);
        break;
    case K_SUNLIGHT:
        p->sunlight = PROFILE_SUNLIGHT_UNKNOWN;
        for (int s = PROFILE_SUNLIGHT_NONE; s <= PROFILE_SUNLIGHT_DIRECT; s++)
            if (strcmp(val, sunlight_names[s]) == 0)
                p->sunlight = (enum profile_sunlight)s;
        if (p->sunlight == PROFILE_SUNLIGHT_UNKNOWN)
            BAD("line %d: sunlight must be none, indirect or direct", line);
        break;
    case K_LAMP_ON: case K_LAMP_OFF:
        if (parse_hour(val, &h) != 0 || h > 23)
            BAD("line %d: %s must be a whole hour 0 to 23", line, key_names[k]);
        if (k == K_LAMP_ON)
            p->lamp_on_hour = (uint8_t)h;
        else
            p->lamp_off_hour = (uint8_t)h;
        break;
    case K_MIST_EVERY:
        if (parse_uint4(val, &h) != 0 || h < MIST_EVERY_MIN || h > MIST_EVERY_MAX)
            BAD("line %d: mist_every_min must be a whole number %d to %d", line, MIST_EVERY_MIN,
                MIST_EVERY_MAX);
        p->mist_every_min = (uint16_t)h;
        break;
    case K_MIST_RUN:
        if (parse_uint4(val, &h) != 0 || h < 1 || h > MIST_RUN_MAX)
            BAD("line %d: mist_run_s must be a whole number 1 to %d", line, MIST_RUN_MAX);
        p->mist_run_s = (uint16_t)h;
        break;
    default:
        break;
    }
    return 0;
}

#define BIT(k) (1u << (k))
#define REQUIRED (BIT(K_NAME) | BIT(K_SPECIES) | BIT(K_RH_MIN) | BIT(K_RH_MAX) | \
                  BIT(K_TEMP_MIN) | BIT(K_TEMP_MAX))
#define NIGHT (BIT(K_NIGHT_RH_MIN) | BIT(K_NIGHT_RH_MAX) | BIT(K_NIGHT_TEMP_MIN) | \
               BIT(K_NIGHT_TEMP_MAX))
#define AC (BIT(K_AC_SET) | BIT(K_AC_RANGE))
#define LAMP (BIT(K_LAMP_ON) | BIT(K_LAMP_OFF))
#define MIST (BIT(K_MIST_EVERY) | BIT(K_MIST_RUN))

int profile_parse(const char *text, size_t len, struct profile *out, char *err, size_t el)
{
    unsigned seen = 0;
    int line = 0, first = 1;
    const char *p = text, *end = text + len;

    memset(out, 0, sizeof(*out));
    if (len > PROFILE_MAX_BYTES)
        BAD("file is larger than %d bytes", PROFILE_MAX_BYTES);
    if (memchr(text, '\0', len))
        BAD("file contains a NUL byte");

    while (p < end) {
        const char *ls = p;
        const char *nl = memchr(ls, '\n', (size_t)(end - ls));
        size_t n = (size_t)((nl ? nl : end) - ls);
        char buf[PROFILE_MAX_BYTES + 1], *eq;
        int k;

        line++;
        p = nl ? nl + 1 : end;
        if (memchr(ls, '\r', n))
            BAD("line %d: carriage return (use LF line endings)", line);
        if (n == 0 || ls[0] == '#')
            continue;
        memcpy(buf, ls, n);
        buf[n] = '\0';
        eq = strchr(buf, '=');
        if (!eq)
            BAD("line %d: expected key=value", line);
        *eq++ = '\0';
        for (k = 0; k < K_COUNT; k++)
            if (strcmp(buf, key_names[k]) == 0)
                break;
        if (k == K_COUNT)
            BAD("line %d: unknown key \"%.40s\"", line, buf);
        if (first && k != K_FORMAT)
            BAD("line %d: the first entry must be format=1", line);
        if (seen & BIT(k))
            BAD("line %d: %s given twice", line, key_names[k]);
        seen |= BIT(k);
        first = 0;
        if (k == K_FORMAT) {
            if (strcmp(eq, "1") != 0)
                BAD("line %d: unsupported format \"%.20s\" (this build reads format=1)", line, eq);
            continue;
        }
        if (apply(out, k, eq, line, err, el) != 0)
            return -1;
    }

    if (!(seen & BIT(K_FORMAT)))
        BAD("missing format=1");
    for (int k = 0; k < K_COUNT; k++)
        if ((REQUIRED & BIT(k)) && !(seen & BIT(k)))
            BAD("missing required key %s", key_names[k]);
    if ((seen & NIGHT) != 0 && (seen & NIGHT) != NIGHT)
        BAD("night_rh_min, night_rh_max, night_temp_min and night_temp_max must all be given or none");
    if ((seen & AC) != 0 && (seen & AC) != AC)
        BAD("ac_setpoint_c and ac_range_c must both be given or neither");
    if ((seen & LAMP) != 0 && (seen & LAMP) != LAMP)
        BAD("lamp_on_hour and lamp_off_hour must both be given or neither");
    if ((seen & MIST) != 0 && (seen & MIST) != MIST)
        BAD("mist_every_min and mist_run_s must both be given or neither");
    out->has_night = (seen & NIGHT) != 0;
    out->has_ac = (seen & AC) != 0;
    out->has_lamp = (seen & LAMP) != 0;
    out->has_mist = (seen & MIST) != 0;
    return profile_validate(out, err, el);
}

/* ---------------------------------------------------------- serialization */

int profile_serialize(const struct profile *p, char *buf, size_t len, char *err, size_t el)
{
    size_t used = 0;
    char a[16], b[16];

    if (profile_validate(p, err, el) != 0)
        return -1;

#define EMIT(...)                                                        \
    do {                                                                 \
        int n_ = snprintf(buf + used, len - used, __VA_ARGS__);          \
        if (n_ < 0 || (size_t)n_ >= len - used)                          \
            BAD("output buffer too small");                              \
        used += (size_t)n_;                                              \
    } while (0)

    if (len == 0)
        BAD("output buffer too small");
    EMIT("format=1\nname=%s\nspecies_preset=%s\n", p->name, p->species_preset);
    if (p->location_label[0])
        EMIT("location_label=%s\n", p->location_label);
    fmt_x10(a, sizeof(a), p->rh_min);
    fmt_x10(b, sizeof(b), p->rh_max);
    EMIT("target_rh_min=%s\ntarget_rh_max=%s\n", a, b);
    fmt_x10(a, sizeof(a), p->temp_min);
    fmt_x10(b, sizeof(b), p->temp_max);
    EMIT("target_temp_min=%s\ntarget_temp_max=%s\n", a, b);
    if (p->has_night) {
        fmt_x10(a, sizeof(a), p->night_rh_min);
        fmt_x10(b, sizeof(b), p->night_rh_max);
        EMIT("night_rh_min=%s\nnight_rh_max=%s\n", a, b);
        fmt_x10(a, sizeof(a), p->night_temp_min);
        fmt_x10(b, sizeof(b), p->night_temp_max);
        EMIT("night_temp_min=%s\nnight_temp_max=%s\n", a, b);
    }
    if (p->has_ac) {
        fmt_x10(a, sizeof(a), p->ac_setpoint_c);
        fmt_x10(b, sizeof(b), p->ac_range_c);
        EMIT("ac_setpoint_c=%s\nac_range_c=%s\n", a, b);
    }
    if (p->sunlight != PROFILE_SUNLIGHT_UNKNOWN)
        EMIT("sunlight=%s\n", sunlight_names[p->sunlight]);
    if (p->has_lamp)
        EMIT("lamp_on_hour=%d\nlamp_off_hour=%d\n", p->lamp_on_hour, p->lamp_off_hour);
    if (p->has_mist)
        EMIT("mist_every_min=%d\nmist_run_s=%d\n", p->mist_every_min, p->mist_run_s);
    if (p->notes[0])
        EMIT("notes=%s\n", p->notes);
#undef EMIT
    return (int)used;
}

/* ------------------------------------------------------------------ files */

/* Reads up to cap bytes of path into buf. Returns the length, -1 on error
 * (errno set; EFBIG if the file is longer than cap). */
static ssize_t read_small(const char *path, char *buf, size_t cap, char *err, size_t el)
{
    size_t got = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC), e;

    if (fd < 0) {
        e = errno;
        set_err(err, el, e == ENOENT ? "no such file" : "cannot open: %s", strerror(e));
        errno = e;
        return -1;
    }
    while (got < cap + 1) { /* one extra byte to notice a file that is too long */
        ssize_t n = read(fd, buf + got, cap + 1 - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            e = errno;
            set_err(err, el, "read failed: %s", strerror(e));
            close(fd);
            errno = e;
            return -1;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    if (close(fd) != 0) {
        e = errno;
        set_err(err, el, "close failed: %s", strerror(e));
        errno = e;
        return -1;
    }
    if (got > cap) {
        set_err(err, el, "file is larger than %zu bytes", cap);
        errno = EFBIG;
        return -1;
    }
    return (ssize_t)got;
}

int profile_load(const char *dir, const char *name, struct profile *out, char *err, size_t el)
{
    char path[512], text[PROFILE_MAX_BYTES + 1];
    ssize_t n;
    int e;

    memset(out, 0, sizeof(*out));
    if (!profile_name_ok(name)) {
        set_err(err, el, "not a legal profile name");
        errno = EINVAL;
        return -1;
    }
    if (snprintf(path, sizeof(path), "%s/%s.profile", dir, name) >= (int)sizeof(path)) {
        set_err(err, el, "path too long");
        errno = ENAMETOOLONG;
        return -1;
    }
    n = read_small(path, text, PROFILE_MAX_BYTES, err, el);
    if (n < 0)
        return -1;
    if (profile_parse(text, (size_t)n, out, err, el) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (strcmp(out->name, name) != 0) {
        set_err(err, el, "file is %s.profile but contains name=%s", name, out->name);
        e = EINVAL;
        memset(out, 0, sizeof(*out));
        errno = e;
        return -1;
    }
    return 0;
}

int profile_active_name(const char *dir, char *name, size_t name_len)
{
    char path[512], text[PROFILE_NAME_MAX + 4];
    ssize_t n;
    char *nl;

    if (snprintf(path, sizeof(path), "%s/active", dir) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    n = read_small(path, text, sizeof(text) - 1, NULL, 0);
    if (n < 0)
        return errno == ENOENT ? 1 : -1;
    text[n] = '\0';
    nl = strchr(text, '\n');
    if (nl)
        *nl = '\0';
    if (!profile_name_ok(text) || strlen(text) >= name_len) {
        errno = EINVAL;
        return -1;
    }
    strcpy(name, text);
    return 0;
}
