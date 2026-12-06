#include "dht_iio.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DHT11_NAME_PREFIX "dht11"

/* Reads a whole small text file into buf (NUL-terminated), trimming a
 * trailing newline/carriage return. Returns 0, or -1 with errno set: from
 * fopen() if the file does not exist or is not readable, or whatever the
 * failing read left it as (e.g. the dht11 driver's own ETIMEDOUT/EIO),
 * falling back to EIO only if the read somehow left errno at 0 (not
 * merely short: an empty file is not an error here, the caller's parser
 * rejects empty content on its own terms). */
static int read_small_file(const char *path, char *buf, size_t len)
{
    FILE *f = fopen(path, "r");
    size_t n;

    if (!f)
        return -1;
    n = fread(buf, 1, len - 1, f);
    if (n == 0 && ferror(f)) {
        int e = errno ? errno : EIO;

        fclose(f);
        errno = e;
        return -1;
    }
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = '\0';
    return 0;
}

int dht_iio_find(char *dir, size_t len, const char *base_dir)
{
    DIR *d = opendir(base_dir);
    struct dirent *e;

    if (!d)
        return -1; /* errno set by opendir(); base_dir itself is unusable */

    for (;;) {
        char name_path[PATH_MAX], name[128];

        /* readdir() returns NULL both at end-of-directory and on error,
         * distinguished only by whether it left errno set; reset it
         * right at the call so a failure from a candidate skipped in an
         * earlier iteration below (e.g. a missing "name" file, which
         * leaves errno == ENOENT from that fopen) is never mistaken for
         * one from readdir() itself. */
        errno = 0;
        e = readdir(d);
        if (!e)
            break;

        if (e->d_name[0] == '.')
            continue;
        if (snprintf(name_path, sizeof(name_path), "%s/%s/name", base_dir, e->d_name) >=
            (int)sizeof(name_path))
            continue;
        if (read_small_file(name_path, name, sizeof(name)) != 0)
            continue;
        if (strncmp(name, DHT11_NAME_PREFIX, strlen(DHT11_NAME_PREFIX)) != 0)
            continue;
        if (snprintf(dir, len, "%s/%s", base_dir, e->d_name) >= (int)len) {
            closedir(d);
            errno = ENAMETOOLONG;
            return -1;
        }
        closedir(d);
        return 0;
    }
    if (errno != 0) {
        closedir(d);
        return -1; /* a mid-scan readdir() failure, not "no device" */
    }
    closedir(d);
    errno = ENOENT;
    return -1;
}

/* Parses a milli-unit integer (e.g. "17800\n", 17.800 degC) into x10
 * units (178). Rejects anything that is not a clean integer: trailing
 * content besides whitespace, no digits at all, or overflow. Integer
 * division truncates toward zero, which loses nothing here: the DHT11
 * resolves 0.1 degC / whole %RH (record.h), so the kernel driver's
 * milli-unit values are always exact multiples of 100 -- confirmed on the
 * Pi (docs/DESIGN.md section 5: e.g. 19800, 46000). */
static int parse_milli_to_tenths(const char *s, long *out)
{
    char *end;
    long v;

    errno = 0;
    v = strtol(s, &end, 10);
    if (end == s) {
        errno = EINVAL;
        return -1;
    }
    while (*end == ' ' || *end == '\t')
        end++;
    if (errno == ERANGE)
        return -1;
    if (*end != '\0') {
        errno = EINVAL;
        return -1;
    }
    *out = v / 100;
    return 0;
}

int dht_iio_read(const char *dir, int16_t *temp_c_x10, uint16_t *rh_x10)
{
    char path[PATH_MAX], buf[64];
    long temp, rh;

    if (snprintf(path, sizeof(path), "%s/in_temp_input", dir) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (read_small_file(path, buf, sizeof(buf)) != 0 || parse_milli_to_tenths(buf, &temp) != 0)
        return -1; /* errno set by whichever call failed */
    if (temp < INT16_MIN || temp > INT16_MAX) {
        errno = ERANGE;
        return -1;
    }

    if (snprintf(path, sizeof(path), "%s/in_humidityrelative_input", dir) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (read_small_file(path, buf, sizeof(buf)) != 0 || parse_milli_to_tenths(buf, &rh) != 0)
        return -1;
    if (rh < 0 || rh > UINT16_MAX) {
        errno = ERANGE;
        return -1;
    }

    *temp_c_x10 = (int16_t)temp;
    *rh_x10 = (uint16_t)rh;
    return 0;
}
