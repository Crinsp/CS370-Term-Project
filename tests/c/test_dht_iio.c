/*
 * Unit tests for dht_iio.c against a fake sysfs tree under a temp dir
 * (docs/DESIGN.md section 5's dht11 IIO layout), not real hardware: a
 * device dir with a "name" file and in_temp_input/in_humidityrelative_input
 * channel files, built and torn down by each test case.
 */
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "dht_iio.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static char base[] = "/tmp/cs370-test-dht-iio-XXXXXX";

static void write_file(const char *path, const char *content)
{
    FILE *f = fopen(path, "w");

    if (!f) {
        perror(path);
        return;
    }
    if (content && fputs(content, f) < 0)
        perror(path);
    fclose(f);
}

static char case_dir[300];

static void use_case(const char *name)
{
    snprintf(case_dir, sizeof(case_dir), "%s/%s", base, name);
    if (mkdir(case_dir, 0700) != 0)
        perror("mkdir case dir");
}

/* Builds <case_dir>/<dir_name> as one fake IIO device dir, writing "name",
 * "in_temp_input" and "in_humidityrelative_input" from dev_name/temp/rh --
 * any of which, passed NULL, is simply not created, so a test can model a
 * device missing that one file. */
static void make_device(const char *dir_name, const char *dev_name, const char *temp,
                         const char *rh)
{
    char dir[PATH_MAX], path[PATH_MAX + 32];

    if (snprintf(dir, sizeof(dir), "%s/%s", case_dir, dir_name) >= (int)sizeof(dir)) {
        fprintf(stderr, "device dir name too long: %s\n", dir_name);
        return;
    }
    if (mkdir(dir, 0700) != 0)
        perror("mkdir device dir");
    if (dev_name && snprintf(path, sizeof(path), "%s/name", dir) < (int)sizeof(path))
        write_file(path, dev_name);
    if (temp && snprintf(path, sizeof(path), "%s/in_temp_input", dir) < (int)sizeof(path))
        write_file(path, temp);
    if (rh && snprintf(path, sizeof(path), "%s/in_humidityrelative_input", dir) < (int)sizeof(path))
        write_file(path, rh);
}

/* Recursively removes dir and everything under it, built by this file's
 * own use_case()/make_device() calls. A manual opendir/unlink/rmdir walk
 * avoids a shell and its quoting rules; these trees are shallow (one
 * level of device subdirs), so recursion depth is not a concern. */
static void remove_tree(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    if (!d) {
        perror("remove_tree opendir");
        return;
    }
    while ((e = readdir(d)) != NULL) {
        char path[PATH_MAX];
        struct stat st;

        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int)sizeof(path))
            continue;
        if (lstat(path, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode))
            remove_tree(path);
        else if (unlink(path) != 0)
            perror("remove_tree unlink");
    }
    closedir(d);
    if (rmdir(dir) != 0)
        perror("remove_tree rmdir");
}

/* A device whose name starts with "dht11" (the real one is "dht11@4", the
 * GPIO number after it) is found among unrelated devices, and its
 * readings convert from milli-units to record.h's x10 units correctly,
 * including a negative temperature. */
static void test_find_and_read_normal(void)
{
    char dir[PATH_MAX];
    int16_t temp_c;
    uint16_t rh;

    use_case("normal");
    make_device("iio:device0", "some_other_sensor\n", "1\n", "1\n");
    make_device("iio:device1", "dht11@4\n", "19800\n", "46000\n");

    CHECK(dht_iio_find(dir, sizeof(dir), case_dir) == 0);
    CHECK(strstr(dir, "iio:device1") != NULL);
    CHECK(dht_iio_read(dir, &temp_c, &rh) == 0);
    CHECK(temp_c == 198);
    CHECK(rh == 460);

    /* A negative reading (well below freezing) still converts cleanly. */
    make_device("iio:device2", "dht11@7\n", "-5200\n", "90000\n");
    {
        char dir2[PATH_MAX];

        snprintf(dir2, sizeof(dir2), "%s/iio:device2", case_dir);
        CHECK(dht_iio_read(dir2, &temp_c, &rh) == 0);
        CHECK(temp_c == -52);
        CHECK(rh == 900);
    }

    remove_tree(case_dir);
}

/* No device anywhere under base_dir (an empty tree, or none whose name
 * starts with "dht11"): dht_iio_find() fails with ENOENT, matching what a
 * Pi with no dht11 overlay loaded looks like. */
static void test_missing_device(void)
{
    char dir[PATH_MAX];

    use_case("missing");
    CHECK(dht_iio_find(dir, sizeof(dir), case_dir) == -1 && errno == ENOENT);

    make_device("iio:device0", "tsl2591\n", NULL, NULL); /* present, but not a dht11 */
    CHECK(dht_iio_find(dir, sizeof(dir), case_dir) == -1 && errno == ENOENT);

    remove_tree(case_dir);
}

/* base_dir itself does not exist: dht_iio_find() fails (opendir's errno,
 * not necessarily ENOENT if it were some other access problem, but here
 * it is a plain missing directory). */
static void test_base_dir_missing(void)
{
    char dir[PATH_MAX], missing[PATH_MAX];

    use_case("basemissing");
    snprintf(missing, sizeof(missing), "%s/does-not-exist", case_dir);
    errno = 0;
    CHECK(dht_iio_find(dir, sizeof(dir), missing) == -1 && errno == ENOENT);
    remove_tree(case_dir);
}

/* Every way a read can fail short of the device vanishing outright: a
 * missing channel file, an unreadable one, empty content, non-numeric
 * content, and trailing garbage after the number. Each must fail cleanly
 * (the caller turns this into one MISSING record, not a crash). */
static void test_failed_reads(void)
{
    char dir[PATH_MAX];
    int16_t temp_c;
    uint16_t rh;

    use_case("failread");

    make_device("missing-temp", "dht11@4\n", NULL, "46000\n");
    snprintf(dir, sizeof(dir), "%s/missing-temp", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == ENOENT);

    make_device("missing-rh", "dht11@4\n", "19800\n", NULL);
    snprintf(dir, sizeof(dir), "%s/missing-rh", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == ENOENT);

    make_device("empty", "dht11@4\n", "", "46000\n");
    snprintf(dir, sizeof(dir), "%s/empty", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == EINVAL);

    make_device("garbage", "dht11@4\n", "not-a-number\n", "46000\n");
    snprintf(dir, sizeof(dir), "%s/garbage", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == EINVAL);

    make_device("trailing-junk", "dht11@4\n", "19800 extra\n", "46000\n");
    snprintf(dir, sizeof(dir), "%s/trailing-junk", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == EINVAL);

    make_device("unreadable", "dht11@4\n", "19800\n", "46000\n");
    snprintf(dir, sizeof(dir), "%s/unreadable/in_temp_input", case_dir);
    CHECK(chmod(dir, 0000) == 0);
    snprintf(dir, sizeof(dir), "%s/unreadable", case_dir);
    if (geteuid() != 0) { /* root ignores the permission bit */
        errno = 0;
        CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == EACCES);
    }

    remove_tree(case_dir);
}

/* dht_iio_find()'s own path doesn't fit the caller's buffer: fails with
 * ENAMETOOLONG rather than silently truncating. */
static void test_find_path_too_long(void)
{
    char dir[4];

    use_case("toolong");
    make_device("iio:device0", "dht11@4\n", "19800\n", "46000\n");
    CHECK(dht_iio_find(dir, sizeof(dir), case_dir) == -1 && errno == ENAMETOOLONG);
    remove_tree(case_dir);
}

/* Values dht_iio_read() must reject even though they parse cleanly as
 * integers: one outside int16_t's range (would silently wrap on cast
 * otherwise), a negative humidity, and a number so large strtol() itself
 * overflows. Each fails with errno set (ERANGE, per dht_iio.h), not left
 * at some stale or zero value. */
static void test_out_of_range_values(void)
{
    char dir[PATH_MAX];
    int16_t temp_c;
    uint16_t rh;

    use_case("outofrange");

    make_device("temp-too-big", "dht11@4\n", "4000000\n", "46000\n"); /* 40000 x10 > INT16_MAX */
    snprintf(dir, sizeof(dir), "%s/temp-too-big", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == ERANGE);

    make_device("rh-negative", "dht11@4\n", "19800\n", "-1000\n");
    snprintf(dir, sizeof(dir), "%s/rh-negative", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == ERANGE);

    make_device("strtol-overflow", "dht11@4\n", "99999999999999999999\n", "46000\n");
    snprintf(dir, sizeof(dir), "%s/strtol-overflow", case_dir);
    errno = 0;
    CHECK(dht_iio_read(dir, &temp_c, &rh) == -1 && errno == ERANGE);

    remove_tree(case_dir);
}

/* parse_milli_to_tenths() tolerates trailing whitespace after the number
 * (a quirk of the parser, not something the kernel is known to emit) --
 * confirms it is accepted deliberately rather than by accident. */
static void test_trailing_whitespace_accepted(void)
{
    char dir[PATH_MAX];
    int16_t temp_c;
    uint16_t rh;

    use_case("whitespace");
    make_device("dev", "dht11@4\n", "19800 \n", "46000\t\n");
    snprintf(dir, sizeof(dir), "%s/dev", case_dir);
    CHECK(dht_iio_read(dir, &temp_c, &rh) == 0);
    CHECK(temp_c == 198);
    CHECK(rh == 460);
    remove_tree(case_dir);
}

int main(void)
{
    if (!mkdtemp(base)) {
        perror("mkdtemp");
        return 1;
    }

    test_find_and_read_normal();
    test_missing_device();
    test_base_dir_missing();
    test_failed_reads();
    test_find_path_too_long();
    test_out_of_range_values();
    test_trailing_whitespace_accepted();

    if (rmdir(base) != 0)
        perror("rmdir test dir");

    if (failures == 0)
        puts("test_dht_iio: ok");
    return failures ? 1 : 0;
}
