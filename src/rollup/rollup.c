/* Rollup library: row format, minute accumulator, day files, retention,
 * cursor, and read-only access to the store's segments. See rollup.h. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "rollup.h"
#include "seglog.h" /* struct seglog_header, SEGLOG_MAGIC, SEGLOG_VERSION: read-only use */

#define DAY_PREFIX "roll-"
#define DAY_SUFFIX ".cs370r"
#define DAY_NAME_LEN 20 /* roll-YYYYMMDD.cs370r */
#define CURSOR_FILE "cursor"
#define CURSOR_TMP  "cursor.tmp"
#define SECONDS_PER_DAY 86400u

/* ------------------------------------------------------------------ helpers */

static int join(char *out, size_t len, const char *dir, const char *name)
{
    int n = snprintf(out, len, "%s/%s", dir, name);

    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        fprintf(stderr, "rollup: path %s/%s: %s\n", dir, name, strerror(errno));
        return -1;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t len)
{
    const char *p = buf;

    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int e;

    if (fd < 0) {
        fprintf(stderr, "rollup: open dir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    if (fsync(fd) != 0) {
        e = errno;
        fprintf(stderr, "rollup: fsync dir %s: %s\n", dir, strerror(e));
        close(fd);
        errno = e;
        return -1;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "rollup: close dir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    return 0;
}

/* Days-since-epoch <-> civil date (Howard Hinnant's algorithms). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    int64_t era;
    unsigned yoe, doy, doe;

    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
    int64_t era;
    unsigned doe, yoe, doy, mp;

    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = (int64_t)yoe + era * 400 + (*m <= 2);
}

/* ---------------------------------------------------------------------- row */

void rollup_row_seal(struct rollup_row *row)
{
    row->reserved0 = 0;
    row->crc32 = crc32_of(row, offsetof(struct rollup_row, crc32));
}

int rollup_row_valid(const struct rollup_row *row)
{
    if (row->crc32 != crc32_of(row, offsetof(struct rollup_row, crc32)))
        return 0;
    if (row->metric >= ROLLUP_METRIC_COUNT || row->reserved0 != 0)
        return 0;
    if (row->minute_s % 60 != 0)
        return 0;
    if ((uint32_t)row->n_used + row->n_suspect + row->n_missing > row->n_total)
        return 0;
    if (row->n_fake > row->n_total)
        return 0;
    if (!isfinite(row->min) || !isfinite(row->max) || !isfinite(row->mean))
        return 0;
    return 1;
}

/* -------------------------------------------------------------- accumulator */

static void stat_reset(struct rollup_stat *s)
{
    memset(s, 0, sizeof(*s));
}

void rollup_acc_init(struct rollup_acc *a)
{
    memset(a, 0, sizeof(*a));
}

size_t rollup_acc_emit(struct rollup_acc *a, struct rollup_row rows[ROLLUP_METRIC_COUNT])
{
    size_t n = 0;

    if (!a->open)
        return 0;
    for (int m = 0; m < ROLLUP_METRIC_COUNT; m++) {
        const struct rollup_stat *s = &a->stat[m];
        struct rollup_row *row;

        if (s->n_total == 0)
            continue;
        row = &rows[n++];
        memset(row, 0, sizeof(*row));
        row->minute_s = a->minute_s;
        row->metric = (uint8_t)m;
        row->n_total = (uint16_t)s->n_total;
        row->n_used = (uint16_t)s->n_used;
        row->n_suspect = (uint16_t)s->n_suspect;
        row->n_missing = (uint16_t)s->n_missing;
        row->n_fake = (uint16_t)s->n_fake;
        if (s->n_used > 0) {
            row->min = (float)s->min;
            row->max = (float)s->max;
            row->mean = (float)(s->sum / s->n_used);
        }
        rollup_row_seal(row);
    }
    a->open = 0;
    for (int m = 0; m < ROLLUP_METRIC_COUNT; m++)
        stat_reset(&a->stat[m]);
    return n;
}

static void stat_add(struct rollup_stat *s, uint8_t flags, double v)
{
    if (s->n_total >= UINT16_MAX) /* row fields are u16; 150 a minute is normal */
        return;
    s->n_total++;
    if (flags & CS370_FLAG_FAKE)
        s->n_fake++;
    if (flags & CS370_FLAG_MISSING) {
        s->n_missing++;
    } else if (flags & CS370_FLAG_SUSPECT) {
        s->n_suspect++;
    } else {
        if (s->n_used == 0 || v < s->min)
            s->min = v;
        if (s->n_used == 0 || v > s->max)
            s->max = v;
        s->sum += v;
        s->n_used++;
    }
}

size_t rollup_acc_add(struct rollup_acc *a, const struct cs370_record *r,
                      struct rollup_row rows[ROLLUP_METRIC_COUNT])
{
    uint32_t minute = r->wall_s - r->wall_s % 60;
    size_t emitted = 0;

    if (a->open && a->minute_s != minute)
        emitted = rollup_acc_emit(a, rows);
    if (!a->open) {
        a->open = 1;
        a->minute_s = minute;
    }
    if (r->source == CS370_SOURCE_DHT) {
        stat_add(&a->stat[ROLLUP_RH], r->flags, r->rh / 10.0);
        stat_add(&a->stat[ROLLUP_TEMP], r->flags, r->temp_c / 10.0);
    } else {
        stat_add(&a->stat[ROLLUP_LUX], r->flags, (double)r->lux);
    }
    return emitted;
}

/* ---------------------------------------------------------------- day files */

int rollup_day_name(uint32_t wall_s, char *buf, size_t len)
{
    int64_t y;
    unsigned m, d;
    int n;

    civil_from_days(wall_s / SECONDS_PER_DAY, &y, &m, &d);
    n = snprintf(buf, len, DAY_PREFIX "%04" PRId64 "%02u%02u" DAY_SUFFIX, y, m, d);
    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int64_t rollup_name_day(const char *name)
{
    unsigned y = 0, m, d;
    int64_t z, y2;
    unsigned m2, d2;

    if (strlen(name) != DAY_NAME_LEN || strncmp(name, DAY_PREFIX, 5) != 0 ||
        strcmp(name + 13, DAY_SUFFIX) != 0)
        return -1;
    for (int i = 5; i < 13; i++)
        if (name[i] < '0' || name[i] > '9')
            return -1;
    for (int i = 5; i < 9; i++)
        y = y * 10 + (unsigned)(name[i] - '0');
    m = (unsigned)((name[9] - '0') * 10 + (name[10] - '0'));
    d = (unsigned)((name[11] - '0') * 10 + (name[12] - '0'));
    if (m < 1 || m > 12 || d < 1 || d > 31)
        return -1;
    z = days_from_civil(y, m, d);
    civil_from_days(z, &y2, &m2, &d2); /* rejects e.g. Feb 30 */
    if (y2 != (int64_t)y || m2 != m || d2 != d)
        return -1;
    return z;
}

int rollup_append(const char *dir, const struct rollup_row *rows, size_t n)
{
    char name[DAY_NAME_LEN + 1], path[PATH_MAX];
    struct stat st;
    off_t start;
    int fd = -1, created = 0, e;

    if (n == 0)
        return 0;
    for (size_t i = 1; i < n; i++) {
        if (rows[i].minute_s / SECONDS_PER_DAY != rows[0].minute_s / SECONDS_PER_DAY) {
            errno = EINVAL;
            fprintf(stderr, "rollup: append: rows span more than one day\n");
            return -1;
        }
    }
    if (rollup_day_name(rows[0].minute_s, name, sizeof(name)) != 0 ||
        join(path, sizeof(path), dir, name) != 0)
        return -1;

    fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd >= 0) {
        created = 1;
    } else if (errno == EEXIST) {
        fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    }
    if (fd < 0) {
        e = errno;
        fprintf(stderr, "rollup: open %s: %s\n", path, strerror(e));
        errno = e; /* callers tell ENOSPC from other failures */
        return -1;
    }
    if (fstat(fd, &st) != 0) {
        e = errno;
        fprintf(stderr, "rollup: fstat %s: %s\n", path, strerror(e));
        errno = e;
        goto fail;
    }
    start = st.st_size;
    if (start % ROLLUP_ROW_SIZE != 0) { /* a crash tore the last row; appending would misalign */
        off_t whole = start - start % ROLLUP_ROW_SIZE;
        fprintf(stderr, "rollup: %s has a torn tail, truncating %lld bytes\n", path,
                (long long)(start - whole));
        if (ftruncate(fd, whole) != 0) {
            e = errno;
            fprintf(stderr, "rollup: ftruncate %s: %s\n", path, strerror(e));
            errno = e;
            goto fail;
        }
        start = whole;
    }
    if (write_all(fd, rows, n * sizeof(*rows)) != 0) {
        e = errno;
        fprintf(stderr, "rollup: write %s: %s\n", path, strerror(e));
        if (ftruncate(fd, start) != 0)
            fprintf(stderr, "rollup: ftruncate %s: %s\n", path, strerror(errno));
        errno = e;
        goto fail;
    }
    if (fdatasync(fd) != 0) {
        e = errno;
        fprintf(stderr, "rollup: fdatasync %s: %s\n", path, strerror(e));
        errno = e;
        goto fail;
    }
    if (close(fd) != 0) {
        fd = -1;
        fprintf(stderr, "rollup: close %s: %s\n", path, strerror(errno));
        return -1;
    }
    fd = -1;
    if (created && fsync_dir(dir) != 0)
        return -1;
    return 0;

fail:
    e = errno;
    if (fd >= 0 && close(fd) != 0)
        fprintf(stderr, "rollup: close %s: %s\n", path, strerror(errno));
    errno = e;
    return -1;
}

/* ---------------------------------------------------------------- retention */

struct day_file {
    char     name[DAY_NAME_LEN + 1];
    int64_t  day;
    uint64_t size;
    int      deleted;
};

static int64_t sort_today; /* qsort has no context argument; retain runs single-threaded */

/* Deletion order for the size cap: dated after today (a wrong clock made
 * them), furthest first; then oldest first. */
static int by_deletion_order(const void *pa, const void *pb)
{
    const struct day_file *a = pa, *b = pb;
    int fa = a->day > sort_today, fb = b->day > sort_today;

    if (fa != fb)
        return fb - fa; /* future-dated first */
    if (fa)
        return (a->day < b->day) - (a->day > b->day); /* furthest future first */
    return (a->day > b->day) - (a->day < b->day);     /* oldest first */
}

static int delete_day_file(const char *dir, struct day_file *f)
{
    char path[PATH_MAX];

    if (join(path, sizeof(path), dir, f->name) != 0)
        return -1;
    if (unlink(path) != 0) {
        fprintf(stderr, "rollup: retain unlink %s: %s\n", path, strerror(errno));
        return -1;
    }
    f->deleted = 1;
    fprintf(stderr, "rollup retention deleted %s\n", f->name);
    return 0;
}

int rollup_retain(const char *dir, uint32_t now_wall_s, uint32_t max_days, uint64_t max_bytes)
{
    struct day_file *files = NULL;
    size_t n = 0, cap = 0;
    uint64_t total = 0;
    int64_t today = now_wall_s / SECONDS_PER_DAY;
    int deleted = 0, failed = 0, e;
    DIR *d = opendir(dir);

    if (!d) {
        fprintf(stderr, "rollup: retain opendir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    for (;;) {
        struct dirent *de;
        struct stat st;
        char path[PATH_MAX];
        int64_t day;

        errno = 0;
        de = readdir(d);
        if (!de) {
            if (errno != 0) {
                fprintf(stderr, "rollup: retain readdir %s: %s\n", dir, strerror(errno));
                failed = 1;
            }
            break;
        }
        day = rollup_name_day(de->d_name);
        if (day < 0)
            continue;
        if (join(path, sizeof(path), dir, de->d_name) != 0 || stat(path, &st) != 0) {
            if (errno != ENAMETOOLONG)
                fprintf(stderr, "rollup: retain stat %s: %s\n", path, strerror(errno));
            failed = 1;
            continue;
        }
        if (n == cap) {
            size_t ncap = cap ? cap * 2 : 64;
            struct day_file *nf = realloc(files, ncap * sizeof(*files));
            if (!nf) {
                fprintf(stderr, "rollup: retain: out of memory\n");
                failed = 1;
                break;
            }
            files = nf;
            cap = ncap;
        }
        memcpy(files[n].name, de->d_name, DAY_NAME_LEN + 1);
        files[n].day = day;
        files[n].size = (uint64_t)st.st_size;
        files[n].deleted = 0;
        n++;
    }
    if (closedir(d) != 0) {
        fprintf(stderr, "rollup: retain closedir %s: %s\n", dir, strerror(errno));
        failed = 1;
    }

    for (size_t i = 0; i < n; i++) { /* age */
        if (files[i].day <= today - (int64_t)max_days) {
            if (delete_day_file(dir, &files[i]) == 0)
                deleted++;
            else
                failed = 1;
        }
        if (!files[i].deleted)
            total += files[i].size;
    }

    sort_today = today; /* size cap */
    qsort(files, n, sizeof(*files), by_deletion_order);
    for (size_t i = 0; i < n && total > max_bytes; i++) {
        if (files[i].deleted)
            continue;
        if (delete_day_file(dir, &files[i]) == 0) {
            total -= files[i].size;
            deleted++;
        } else {
            failed = 1;
        }
    }

    e = errno;
    free(files);
    errno = e;
    return failed ? -1 : deleted;
}

/* ------------------------------------------------------------------- cursor */

int rollup_cursor_load(const char *dir, struct rollup_cursor *c)
{
    char path[PATH_MAX], buf[96], *p, *end;
    unsigned long long boot, index, off;
    ssize_t n;
    int fd;

    memset(c, 0, sizeof(*c));
    if (join(path, sizeof(path), dir, CURSOR_FILE) != 0)
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT)
            return 0;
        fprintf(stderr, "rollup: open %s: %s\n", path, strerror(errno));
        return -1;
    }
    do
        n = read(fd, buf, sizeof(buf) - 1);
    while (n < 0 && errno == EINTR);
    if (n < 0) {
        fprintf(stderr, "rollup: read %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "rollup: close %s: %s\n", path, strerror(errno));
        return -1;
    }
    buf[n] = '\0';

    p = buf;
    errno = 0;
    boot = strtoull(p, &end, 10);
    if (end == p || *end != ' ')
        goto bad;
    p = end + 1;
    index = strtoull(p, &end, 10);
    if (end == p || *end != ' ' || index > UINT32_MAX)
        goto bad;
    p = end + 1;
    off = strtoull(p, &end, 10);
    if (end == p || (*end != '\n' && *end != '\0') || errno != 0)
        goto bad;
    c->boot_id = boot;
    c->index = (uint32_t)index;
    c->offset = off;
    return 0;

bad:
    errno = EINVAL;
    fprintf(stderr, "rollup: %s does not hold a cursor\n", path);
    return -1;
}

int rollup_cursor_save(const char *dir, const struct rollup_cursor *c)
{
    char path[PATH_MAX], tmp[PATH_MAX], buf[96];
    int fd, n, e;

    if (join(path, sizeof(path), dir, CURSOR_FILE) != 0 ||
        join(tmp, sizeof(tmp), dir, CURSOR_TMP) != 0)
        return -1;
    n = snprintf(buf, sizeof(buf), "%" PRIu64 " %" PRIu32 " %" PRIu64 "\n", c->boot_id, c->index,
                 c->offset);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        fprintf(stderr, "rollup: open %s: %s\n", tmp, strerror(errno));
        return -1;
    }
    if (write_all(fd, buf, (size_t)n) != 0) {
        fprintf(stderr, "rollup: write %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    if (fsync(fd) != 0) {
        fprintf(stderr, "rollup: fsync %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    if (close(fd) != 0) {
        fd = -1;
        fprintf(stderr, "rollup: close %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    fd = -1;
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "rollup: rename %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    return fsync_dir(dir);

fail:
    e = errno;
    if (fd >= 0)
        close(fd);
    if (unlink(tmp) != 0 && errno != ENOENT)
        fprintf(stderr, "rollup: unlink %s: %s\n", tmp, strerror(errno));
    errno = e;
    return -1;
}

/* ------------------------------------------------------------ store segments */

int rollup_parse_seg_name(const char *name, uint64_t *boot_id, uint32_t *index)
{
    unsigned long long b, i;
    char *end;

    if (strncmp(name, "seg-", 4) != 0 || name[4] < '0' || name[4] > '9')
        return -1;
    errno = 0;
    b = strtoull(name + 4, &end, 10);
    if (errno != 0 || *end != '-' || end[1] < '0' || end[1] > '9')
        return -1;
    i = strtoull(end + 1, &end, 10);
    if (errno != 0 || i > UINT32_MAX || strcmp(end, ".cs370") != 0)
        return -1;
    *boot_id = b;
    *index = (uint32_t)i;
    return 0;
}

int rollup_next_segment(const char *seg_dir, uint64_t boot_id, uint32_t index, uint64_t *nb,
                        uint32_t *ni)
{
    DIR *d = opendir(seg_dir);
    int found = 0, rc;

    if (!d) {
        fprintf(stderr, "rollup: opendir %s: %s\n", seg_dir, strerror(errno));
        return -1;
    }
    for (;;) {
        struct dirent *de;
        uint64_t b;
        uint32_t i;

        errno = 0;
        de = readdir(d);
        if (!de)
            break;
        if (rollup_parse_seg_name(de->d_name, &b, &i) != 0)
            continue;
        if (b < boot_id || (b == boot_id && i <= index))
            continue;
        if (!found || b < *nb || (b == *nb && i < *ni)) {
            *nb = b;
            *ni = i;
            found = 1;
        }
    }
    rc = errno != 0 ? -1 : found;
    if (rc < 0)
        fprintf(stderr, "rollup: readdir %s: %s\n", seg_dir, strerror(errno));
    {
        int e = errno;
        if (closedir(d) != 0) {
            fprintf(stderr, "rollup: closedir %s: %s\n", seg_dir, strerror(errno));
            rc = -1;
        } else {
            errno = e;
        }
    }
    return rc;
}

ssize_t rollup_read_records(const char *seg_dir, uint64_t boot_id, uint32_t index,
                            uint64_t *offset, struct cs370_record *out, size_t max)
{
    char name[64], path[PATH_MAX];
    struct seglog_header h;
    ssize_t n, result = -1;
    int fd, e;

    if (*offset % CS370_RECORD_SIZE != 0) { /* header and records are both 32 bytes */
        errno = EINVAL;
        fprintf(stderr, "rollup: read: offset %" PRIu64 " is not record aligned\n", *offset);
        return -1;
    }
    snprintf(name, sizeof(name), "seg-%" PRIu64 "-%" PRIu32 ".cs370", boot_id, index);
    if (join(path, sizeof(path), seg_dir, name) != 0)
        return -1;
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT)
            fprintf(stderr, "rollup: open %s: %s\n", path, strerror(errno));
        return -1;
    }

    if (*offset < ROLLUP_SEG_HEADER_SIZE) {
        do
            n = pread(fd, &h, sizeof(h), 0);
        while (n < 0 && errno == EINTR);
        if (n < 0) {
            fprintf(stderr, "rollup: read header %s: %s\n", path, strerror(errno));
            goto out;
        }
        if ((size_t)n < sizeof(h)) { /* store is still creating it */
            result = 0;
            goto out;
        }
        if (memcmp(h.magic, SEGLOG_MAGIC, sizeof(h.magic)) != 0 || h.version != SEGLOG_VERSION ||
            h.crc32 != crc32_of(&h, offsetof(struct seglog_header, crc32))) {
            errno = EINVAL;
            fprintf(stderr, "rollup: %s has a bad header\n", path);
            goto out;
        }
        *offset = ROLLUP_SEG_HEADER_SIZE;
    }

    do
        n = pread(fd, out, max * CS370_RECORD_SIZE, (off_t)*offset);
    while (n < 0 && errno == EINTR);
    if (n < 0) {
        fprintf(stderr, "rollup: read %s: %s\n", path, strerror(errno));
        goto out;
    }
    n /= CS370_RECORD_SIZE; /* a trailing partial record waits for the store to finish it */
    *offset += (uint64_t)n * CS370_RECORD_SIZE;
    result = n;

out:
    e = errno;
    if (close(fd) != 0 && result >= 0) {
        fprintf(stderr, "rollup: close %s: %s\n", path, strerror(errno));
        return -1;
    }
    errno = e;
    return result;
}
