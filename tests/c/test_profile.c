/*
 * Unit tests for the profile validator: parse, validate, serialize, load,
 * and the active-profile pointer. Every rejection rule has a case; the
 * point of the validator is that a typo is an error, not a silent default.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "profile.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static char dir[] = "/tmp/cs370-test-profile-XXXXXX";
static char err[PROFILE_ERR_MAX];

#define MIN_OK \
    "format=1\nname=gecko1\nspecies_preset=custom\n" \
    "target_rh_min=40\ntarget_rh_max=60\ntarget_temp_min=24\ntarget_temp_max=30\n"

static int parse(const char *text, struct profile *p)
{
    err[0] = '\0';
    return profile_parse(text, strlen(text), p, err, sizeof(err));
}

/* 1 if text is rejected and the message contains want. */
static int rejects(const char *text, const char *want)
{
    struct profile p;
    int rc = parse(text, &p);

    if (rc == 0 || strstr(err, want) == NULL) {
        fprintf(stderr, "  rejects(%s): rc=%d err=\"%s\"\n", want, rc, err);
        return 0;
    }
    return 1;
}

static void write_file(const char *name, const void *body, size_t len)
{
    char p[PATH_MAX];
    FILE *f;

    snprintf(p, sizeof(p), "%s/%s", dir, name);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) {
        CHECK(fwrite(body, 1, len, f) == len);
        fclose(f);
    }
}

static void test_minimal_and_fields(void)
{
    struct profile p;

    CHECK(parse(MIN_OK, &p) == 0);
    CHECK(strcmp(p.name, "gecko1") == 0 && strcmp(p.species_preset, "custom") == 0);
    CHECK(p.rh_min == 400 && p.rh_max == 600 && p.temp_min == 240 && p.temp_max == 300);
    CHECK(!p.has_night && !p.has_ac && !p.has_lamp);
    CHECK(p.sunlight == PROFILE_SUNLIGHT_UNKNOWN); /* absent means unknown, not none */
    CHECK(p.location_label[0] == '\0' && p.notes[0] == '\0');

    CHECK(parse("# a comment\n\nformat=1\n# another\nname=a\nspecies_preset=custom\n"
                "target_rh_min=0\ntarget_rh_max=100\ntarget_temp_min=0.5\ntarget_temp_max=50",
                &p) == 0); /* blank lines, comments, no trailing newline */
    CHECK(p.rh_min == 0 && p.rh_max == 1000 && p.temp_min == 5 && p.temp_max == 500);
}

/* Written in canonical form (always one decimal), so serialize() must reproduce it exactly. */
static const char *FULL =
    "format=1\nname=Gecko_2-b\nspecies_preset=leopard_gecko\n"
    "location_label=S\xc3\xa3o Paulo, 2nd floor\n"
    "target_rh_min=30.5\ntarget_rh_max=40.0\ntarget_temp_min=26.0\ntarget_temp_max=32.5\n"
    "night_rh_min=35.0\nnight_rh_max=45.0\nnight_temp_min=21.0\nnight_temp_max=25.0\n"
    "ac_setpoint_c=22.5\nac_range_c=1.5\nsunlight=direct\n"
    "lamp_on_hour=7\nlamp_off_hour=19\nnotes=south window, tank on the shelf = fine\n";

static void test_full_and_roundtrip(void)
{
    struct profile p, q;
    char buf[PROFILE_MAX_BYTES], buf2[PROFILE_MAX_BYTES];
    int n, n2;

    CHECK(parse(FULL, &p) == 0);
    CHECK(strcmp(p.location_label, "S\xc3\xa3o Paulo, 2nd floor") == 0);
    CHECK(p.rh_min == 305 && p.temp_max == 325);
    CHECK(p.has_night && p.night_rh_min == 350 && p.night_temp_max == 250);
    CHECK(p.has_ac && p.ac_setpoint_c == 225 && p.ac_range_c == 15);
    CHECK(p.sunlight == PROFILE_SUNLIGHT_DIRECT);
    CHECK(p.has_lamp && p.lamp_on_hour == 7 && p.lamp_off_hour == 19);
    CHECK(strcmp(p.notes, "south window, tank on the shelf = fine") == 0); /* '=' inside a value */

    n = profile_serialize(&p, buf, sizeof(buf), err, sizeof(err));
    CHECK(n > 0 && (size_t)n == strlen(buf));
    CHECK(strcmp(buf, FULL) == 0); /* canonical order is the order FULL is written in */
    CHECK(parse(buf, &q) == 0);
    CHECK(memcmp(&p, &q, sizeof(p)) == 0);
    n2 = profile_serialize(&q, buf2, sizeof(buf2), err, sizeof(err));
    CHECK(n2 == n && strcmp(buf, buf2) == 0);

    /* Minimal profile: optional groups and empty strings are left out. */
    CHECK(parse(MIN_OK, &p) == 0);
    n = profile_serialize(&p, buf, sizeof(buf), err, sizeof(err));
    CHECK(n > 0 && strstr(buf, "night") == NULL && strstr(buf, "ac_") == NULL &&
          strstr(buf, "lamp") == NULL && strstr(buf, "sunlight") == NULL &&
          strstr(buf, "location") == NULL && strstr(buf, "notes") == NULL);
    CHECK(strstr(buf, "target_rh_min=40.0\n") != NULL);

    /* Buffer too small, at every length: refused, never overruns. */
    CHECK(parse(FULL, &p) == 0);
    n = profile_serialize(&p, buf, sizeof(buf), err, sizeof(err));
    for (int len = 0; len <= n; len++) {
        CHECK(profile_serialize(&p, buf2, (size_t)len, err, sizeof(err)) == -1);
    }
    CHECK(profile_serialize(&p, buf2, (size_t)n + 1, err, sizeof(err)) == n);
}

static void test_structure_errors(void)
{
    char big[PROFILE_MAX_BYTES + 64];

    CHECK(rejects("", "missing format"));
    CHECK(rejects("name=a\nformat=1\n", "line 1: the first entry must be format=1"));
    CHECK(rejects("format=2\nname=a\n", "line 1: unsupported format"));
    CHECK(rejects("format=1\nformat=1\n", "format given twice"));
    CHECK(rejects(MIN_OK "name=b\n", "line 8: name given twice"));
    CHECK(rejects(MIN_OK "colour=red\n", "line 8: unknown key \"colour\""));
    CHECK(rejects(MIN_OK "Notes=x\n", "unknown key"));      /* keys are case sensitive */
    CHECK(rejects(MIN_OK "target_rh_min =1\n", "unknown key")); /* no trimming */
    CHECK(rejects(MIN_OK "notes\n", "line 8: expected key=value"));
    CHECK(rejects("format=1\r\nname=a\r\n", "carriage return"));
    CHECK(rejects("format=1\n name=a\n", "unknown key"));
    {
        struct profile p;
        const char with_nul[] = "format=1\nname=a\0b\n";
        CHECK(profile_parse(with_nul, sizeof(with_nul) - 1, &p, err, sizeof(err)) == -1 &&
              strstr(err, "NUL") != NULL);
    }
    CHECK(rejects("format=1\nname=a\nspecies_preset=custom\n", "missing required key target_rh_min"));
    CHECK(rejects("format=1\n" "species_preset=custom\ntarget_rh_min=1\ntarget_rh_max=2\n"
                  "target_temp_min=1\ntarget_temp_max=2\n", "missing required key name"));

    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    CHECK(rejects(big, "larger than"));

    /* All-or-nothing groups. */
    CHECK(rejects(MIN_OK "night_rh_min=40\n", "night_rh_min, night_rh_max"));
    CHECK(rejects(MIN_OK "night_rh_min=40\nnight_rh_max=50\nnight_temp_min=20\n", "must all be given"));
    CHECK(rejects(MIN_OK "ac_setpoint_c=22\n", "both be given or neither"));
    CHECK(rejects(MIN_OK "ac_range_c=2\n", "both be given or neither"));
    CHECK(rejects(MIN_OK "lamp_on_hour=7\n", "both be given or neither"));
}

static void test_numbers(void)
{
    static const char *bad[] = {"55.55", "5.", ".5", "+5", "1e2", "abc", "", " 55", "55 ", "0x10",
                                "-", "--5", "5..5", "12345", "100.1", "101", "-1", "-0.1", "1,5"};
    char text[256];
    struct profile p;

    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        snprintf(text, sizeof(text),
                 "format=1\nname=a\nspecies_preset=custom\ntarget_rh_min=%s\n"
                 "target_rh_max=90\ntarget_temp_min=1\ntarget_temp_max=2\n", bad[i]);
        if (parse(text, &p) == 0 || strstr(err, "target_rh_min") == NULL) {
            fprintf(stderr, "  number \"%s\" was not rejected (%s)\n", bad[i], err);
            failures++;
        }
    }
    CHECK(parse("format=1\nname=a\nspecies_preset=custom\ntarget_rh_min=-0\ntarget_rh_max=0.1\n"
                "target_temp_min=0\ntarget_temp_max=0.1\n", &p) == 0); /* "-0" is 0 */
    CHECK(p.rh_min == 0 && p.rh_max == 1);

    /* Ranges. */
    CHECK(rejects("format=1\nname=a\nspecies_preset=custom\ntarget_rh_min=50\ntarget_rh_max=50\n"
                  "target_temp_min=1\ntarget_temp_max=2\n", "target_rh must satisfy"));
    CHECK(rejects("format=1\nname=a\nspecies_preset=custom\ntarget_rh_min=60\ntarget_rh_max=50\n"
                  "target_temp_min=1\ntarget_temp_max=2\n", "target_rh must satisfy"));
    CHECK(rejects("format=1\nname=a\nspecies_preset=custom\ntarget_rh_min=1\ntarget_rh_max=2\n"
                  "target_temp_min=1\ntarget_temp_max=50.1\n", "target_temp_max"));
    CHECK(rejects(MIN_OK "night_rh_min=50\nnight_rh_max=40\nnight_temp_min=20\nnight_temp_max=25\n",
                  "night_rh must satisfy"));
    CHECK(rejects(MIN_OK "ac_setpoint_c=9.9\nac_range_c=1\n", "ac_setpoint_c"));
    CHECK(rejects(MIN_OK "ac_setpoint_c=35.1\nac_range_c=1\n", "ac_setpoint_c"));
    CHECK(rejects(MIN_OK "ac_setpoint_c=22\nac_range_c=10.1\n", "ac_range_c"));
    CHECK(rejects(MIN_OK "ac_setpoint_c=22\nac_range_c=-1\n", "ac_range_c"));
    CHECK(parse(MIN_OK "ac_setpoint_c=35\nac_range_c=10\n", &p) == 0);
    CHECK(parse(MIN_OK "ac_setpoint_c=10\nac_range_c=0\n", &p) == 0 && p.ac_range_c == 0);
    CHECK(p.has_ac); /* a range of 0 is provided, not absent */
}

static void test_hours_and_enums(void)
{
    struct profile p;

    CHECK(parse(MIN_OK "lamp_on_hour=0\nlamp_off_hour=23\n", &p) == 0);
    CHECK(p.has_lamp && p.lamp_on_hour == 0 && p.lamp_off_hour == 23);
    CHECK(rejects(MIN_OK "lamp_on_hour=24\nlamp_off_hour=1\n", "lamp_on_hour"));
    CHECK(rejects(MIN_OK "lamp_on_hour=07\nlamp_off_hour=19\n", "lamp_on_hour"));
    CHECK(rejects(MIN_OK "lamp_on_hour=x\nlamp_off_hour=19\n", "lamp_on_hour"));
    CHECK(rejects(MIN_OK "lamp_on_hour=7\nlamp_off_hour=\n", "lamp_off_hour"));
    CHECK(rejects(MIN_OK "lamp_on_hour=7\nlamp_off_hour=7\n", "different hours"));

    CHECK(parse(MIN_OK "sunlight=none\n", &p) == 0 && p.sunlight == PROFILE_SUNLIGHT_NONE);
    CHECK(parse(MIN_OK "sunlight=indirect\n", &p) == 0 && p.sunlight == PROFILE_SUNLIGHT_INDIRECT);
    CHECK(rejects(MIN_OK "sunlight=Direct\n", "sunlight must be"));
    CHECK(rejects(MIN_OK "sunlight=\n", "sunlight must be"));
    CHECK(rejects(MIN_OK "sunlight=unknown\n", "sunlight must be")); /* absent is the only unknown */
}

static void test_mist(void)
{
    struct profile p, q;
    char buf[PROFILE_MAX_BYTES];
    int n;

    CHECK(parse(MIN_OK, &p) == 0 && !p.has_mist);
    CHECK(parse(MIN_OK "mist_every_min=240\nmist_run_s=120\n", &p) == 0);
    CHECK(p.has_mist && p.mist_every_min == 240 && p.mist_run_s == 120);
    CHECK(parse(MIN_OK "mist_every_min=60\nmist_run_s=1\n", &p) == 0);
    CHECK(parse(MIN_OK "mist_every_min=1440\nmist_run_s=3600\n", &p) == 0);

    /* All-or-nothing, like the other optional groups. */
    CHECK(rejects(MIN_OK "mist_every_min=240\n", "both be given or neither"));
    CHECK(rejects(MIN_OK "mist_run_s=120\n", "both be given or neither"));

    /* Whole numbers only, in range, no sign, no leading zero. */
    CHECK(rejects(MIN_OK "mist_every_min=59\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=10\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=1441\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=240.0\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=0240\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=-240\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=\nmist_run_s=1\n", "mist_every_min"));
    CHECK(rejects(MIN_OK "mist_every_min=240\nmist_run_s=0\n", "mist_run_s"));
    CHECK(rejects(MIN_OK "mist_every_min=240\nmist_run_s=3601\n", "mist_run_s"));
    CHECK(rejects(MIN_OK "mist_every_min=240\nmist_run_s=12345\n", "mist_run_s"));
    /* A mist that runs as long as the interval is not a schedule. */
    CHECK(rejects(MIN_OK "mist_every_min=60\nmist_run_s=3600\n", "shorter than the interval"));
    CHECK(parse(MIN_OK "mist_every_min=60\nmist_run_s=3599\n", &p) == 0);

    /* Round trip. */
    CHECK(parse(MIN_OK "mist_every_min=240\nmist_run_s=120\n", &p) == 0);
    n = profile_serialize(&p, buf, sizeof(buf), err, sizeof(err));
    CHECK(n > 0 && strstr(buf, "mist_every_min=240\nmist_run_s=120\n") != NULL);
    CHECK(parse(buf, &q) == 0 && memcmp(&p, &q, sizeof(p)) == 0);

    /* validate() catches a bad struct built by hand. */
    p.mist_run_s = 0;
    CHECK(profile_validate(&p, err, sizeof(err)) == -1);
}

static void test_text_fields(void)
{
    struct profile p;
    char text[1024], big[PROFILE_NOTES_MAX + 8];

    CHECK(profile_name_ok("a") && profile_name_ok("Gecko_1-b"));
    CHECK(!profile_name_ok("") && !profile_name_ok("a b") && !profile_name_ok("../x") &&
          !profile_name_ok("a/b") && !profile_name_ok("a.b") && !profile_name_ok("\xc3\xa9"));
    {
        char n32[PROFILE_NAME_MAX + 2];
        memset(n32, 'a', sizeof(n32));
        n32[PROFILE_NAME_MAX] = '\0';
        CHECK(profile_name_ok(n32));
        n32[PROFILE_NAME_MAX] = 'a';
        n32[PROFILE_NAME_MAX + 1] = '\0';
        CHECK(!profile_name_ok(n32));
    }
    CHECK(rejects("format=1\nname=a b\n", "name must be"));
    CHECK(rejects("format=1\nname=\n", "name must be"));
    CHECK(rejects("format=1\nname=a\nspecies_preset=Custom\n", "species_preset"));
    CHECK(rejects("format=1\nname=a\nspecies_preset=\n", "species_preset"));
    CHECK(rejects("format=1\nname=a\nspecies_preset=A_B\n", "species_preset"));
    CHECK(parse(MIN_OK, &p) == 0);

    memset(big, 'n', sizeof(big));
    big[PROFILE_NOTES_MAX] = '\0';
    snprintf(text, sizeof(text), MIN_OK "notes=%s\n", big);
    CHECK(parse(text, &p) == 0 && strlen(p.notes) == PROFILE_NOTES_MAX);
    big[PROFILE_NOTES_MAX] = 'n';
    big[PROFILE_NOTES_MAX + 1] = '\0';
    snprintf(text, sizeof(text), MIN_OK "notes=%s\n", big);
    CHECK(rejects(text, "notes must be"));

    {
        char loc[PROFILE_LOCATION_MAX + 2];
        memset(loc, 'l', sizeof(loc));
        loc[PROFILE_LOCATION_MAX] = '\0';
        snprintf(text, sizeof(text), MIN_OK "location_label=%s\n", loc);
        CHECK(parse(text, &p) == 0);
        loc[PROFILE_LOCATION_MAX] = 'l';
        loc[PROFILE_LOCATION_MAX + 1] = '\0';
        snprintf(text, sizeof(text), MIN_OK "location_label=%s\n", loc);
        CHECK(rejects(text, "location_label must be"));
    }

    /* UTF-8 content rules. */
    static const char *bad_utf8[] = {
        "\xff", "\xc0\x80", "\xc1\xbf", "\xe0\x80\x80", "\xed\xa0\x80", "\xf4\x90\x80\x80",
        "\xf5\x80\x80\x80", "\xc3", "\xe2\x82", "\xc3\x28", "\x80", "\xc2\x85", "a\tb", "a\x7f",
        "a\x01",
    };
    for (size_t i = 0; i < sizeof(bad_utf8) / sizeof(bad_utf8[0]); i++) {
        snprintf(text, sizeof(text), MIN_OK "notes=x%sy\n", bad_utf8[i]);
        if (parse(text, &p) == 0) {
            fprintf(stderr, "  bad text %zu was accepted\n", i);
            failures++;
        }
    }
    CHECK(parse(MIN_OK "notes=\xe2\x82\xac \xf0\x9f\xa6\x8e \xc3\xa9\n", &p) == 0); /* euro, lizard, e-acute */
}

static void test_validate_struct(void)
{
    struct profile p;

    CHECK(parse(MIN_OK, &p) == 0);
    CHECK(profile_validate(&p, err, sizeof(err)) == 0);
    p.rh_min = p.rh_max;
    CHECK(profile_validate(&p, err, sizeof(err)) == -1 && strstr(err, "target_rh") != NULL);
    CHECK(profile_validate(&p, NULL, 0) == -1); /* err is optional */
    CHECK(parse(MIN_OK, &p) == 0);
    p.sunlight = (enum profile_sunlight)9;
    CHECK(profile_validate(&p, err, sizeof(err)) == -1);
    CHECK(parse(MIN_OK, &p) == 0);
    memset(p.notes, 'x', sizeof(p.notes)); /* no terminator: over-long is caught */
    CHECK(profile_validate(&p, err, sizeof(err)) == -1);
    {
        char buf[PROFILE_MAX_BYTES];
        CHECK(profile_serialize(&p, buf, sizeof(buf), err, sizeof(err)) == -1); /* never writes an invalid one */
    }
}

static void test_load_and_active(void)
{
    struct profile p;
    char name[PROFILE_NAME_MAX + 1], big[PROFILE_MAX_BYTES + 100];

    write_file("gecko1.profile", MIN_OK, strlen(MIN_OK));
    CHECK(profile_load(dir, "gecko1", &p, err, sizeof(err)) == 0 && strcmp(p.name, "gecko1") == 0);

    CHECK(profile_load(dir, "nothere", &p, err, sizeof(err)) == -1 && errno == ENOENT);
    CHECK(profile_load(dir, "../etc/passwd", &p, err, sizeof(err)) == -1 && errno == EINVAL);
    CHECK(profile_load(dir, "", &p, err, sizeof(err)) == -1 && errno == EINVAL);

    write_file("other.profile", MIN_OK, strlen(MIN_OK)); /* contains name=gecko1 */
    CHECK(profile_load(dir, "other", &p, err, sizeof(err)) == -1 && errno == EINVAL &&
          strstr(err, "name=gecko1") != NULL);

    write_file("broken.profile", "format=1\nname=broken\n", 21);
    CHECK(profile_load(dir, "broken", &p, err, sizeof(err)) == -1 && errno == EINVAL &&
          strstr(err, "missing required key") != NULL);

    memset(big, '#', sizeof(big));
    write_file("huge.profile", big, sizeof(big));
    CHECK(profile_load(dir, "huge", &p, err, sizeof(err)) == -1 && errno == EFBIG);
    write_file("exact.profile", big, PROFILE_MAX_BYTES); /* at the limit: read fine, fails as invalid */
    CHECK(profile_load(dir, "exact", &p, err, sizeof(err)) == -1 && errno == EINVAL);

    /* Active pointer. */
    CHECK(profile_active_name(dir, name, sizeof(name)) == 1);
    write_file("active", "gecko1\n", 7);
    CHECK(profile_active_name(dir, name, sizeof(name)) == 0 && strcmp(name, "gecko1") == 0);
    write_file("active", "gecko1", 6);
    CHECK(profile_active_name(dir, name, sizeof(name)) == 0 && strcmp(name, "gecko1") == 0);
    write_file("active", "../x\n", 5);
    CHECK(profile_active_name(dir, name, sizeof(name)) == -1 && errno == EINVAL);
    write_file("active", "\n", 1);
    CHECK(profile_active_name(dir, name, sizeof(name)) == -1);
    write_file("active", "gecko1\n", 7);
    CHECK(profile_active_name(dir, name, 6) == -1); /* caller's buffer too small */
    memset(big, 'a', 40);
    write_file("active", big, 40);
    CHECK(profile_active_name(dir, name, sizeof(name)) == -1);
}

int main(void)
{
    char cmd[PATH_MAX + 16];

    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    test_minimal_and_fields();
    test_full_and_roundtrip();
    test_structure_errors();
    test_numbers();
    test_hours_and_enums();
    test_mist();
    test_text_fields();
    test_validate_struct();
    test_load_and_active();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", dir);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_profile: all passed\n");
    return 0;
}
