/*
 * Unit tests for the rollup library: row format, minute accumulator, day
 * files, retention (age and byte cap, with an injected "now"), cursor, and
 * reading the store's segments. Fake segments are built by hand from
 * struct seglog_header so the test does not link the store.
 */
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
#include "seglog.h"

static int failures;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);  \
            failures++;                                                      \
        }                                                                    \
    } while (0)

static char dir[] = "/tmp/cs370-test-rollup-XXXXXX";

#define T0 1767225600u /* 2026-01-01 00:00:00 UTC, a multiple of 86400 */

static void path_of(char *buf, size_t len, const char *name)
{
    snprintf(buf, len, "%s/%s", dir, name);
}

static off_t file_size(const char *name)
{
    char p[PATH_MAX];
    struct stat st;

    path_of(p, sizeof(p), name);
    return stat(p, &st) == 0 ? st.st_size : -1;
}

static void write_bytes(const char *name, const void *buf, size_t len)
{
    char p[PATH_MAX];
    FILE *f;

    path_of(p, sizeof(p), name);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) {
        CHECK(fwrite(buf, 1, len, f) == len);
        fclose(f);
    }
}

static void remove_file(const char *name)
{
    char p[PATH_MAX];

    path_of(p, sizeof(p), name);
    unlink(p);
}

/* A file of `size` zero bytes named like a rollup day file. */
static void make_day_file(const char *name, size_t size)
{
    char *z = calloc(1, size ? size : 1);

    CHECK(z != NULL);
    if (z) {
        write_bytes(name, z, size);
        free(z);
    }
}

static struct cs370_record dht(uint32_t wall_s, int rh_x10, int temp_x10, uint8_t flags)
{
    struct cs370_record r;

    memset(&r, 0, sizeof(r));
    r.wall_s = wall_s;
    r.source = CS370_SOURCE_DHT;
    r.flags = flags;
    if (!(flags & CS370_FLAG_MISSING)) {
        r.rh = (uint16_t)rh_x10;
        r.temp_c = (int16_t)temp_x10;
    }
    cs370_record_seal(&r);
    return r;
}

static struct cs370_record light(uint32_t wall_s, float lux, uint8_t flags)
{
    struct cs370_record r;

    memset(&r, 0, sizeof(r));
    r.wall_s = wall_s;
    r.source = CS370_SOURCE_LIGHT;
    r.flags = flags;
    r.lux = (flags & CS370_FLAG_MISSING) ? 0.0f : lux;
    cs370_record_seal(&r);
    return r;
}

/* ------------------------------------------------------------------- rows */

static void test_row(void)
{
    struct rollup_row r;

    memset(&r, 0, sizeof(r));
    r.minute_s = T0;
    r.metric = ROLLUP_RH;
    r.n_total = 3;
    r.n_used = 2;
    r.n_suspect = 1;
    r.min = 40.0f;
    r.max = 50.0f;
    r.mean = 45.0f;
    rollup_row_seal(&r);
    CHECK(rollup_row_valid(&r));

    r.mean = 46.0f; /* CRC no longer matches */
    CHECK(!rollup_row_valid(&r));
    r.mean = 45.0f;

    struct rollup_row bad = r;
    bad.metric = ROLLUP_METRIC_COUNT;
    rollup_row_seal(&bad);
    CHECK(!rollup_row_valid(&bad));

    bad = r;
    bad.minute_s = T0 + 1;
    rollup_row_seal(&bad);
    CHECK(!rollup_row_valid(&bad));

    bad = r;
    bad.n_used = 5; /* more than n_total */
    rollup_row_seal(&bad);
    CHECK(!rollup_row_valid(&bad));

    bad = r;
    bad.n_fake = 4;
    rollup_row_seal(&bad);
    CHECK(!rollup_row_valid(&bad));

    bad = r;
    bad.max = NAN;
    rollup_row_seal(&bad);
    CHECK(!rollup_row_valid(&bad));

    bad = r;
    bad.reserved0 = 1;
    bad.crc32 = crc32_of(&bad, offsetof(struct rollup_row, crc32));
    CHECK(!rollup_row_valid(&bad));
}

/* ------------------------------------------------------------ accumulator */

static void test_acc(void)
{
    struct rollup_acc a;
    struct rollup_row rows[ROLLUP_METRIC_COUNT];
    struct cs370_record r;
    size_t n;

    rollup_acc_init(&a);
    CHECK(rollup_acc_emit(&a, rows) == 0);

    /* Minute T0: three DHT reads (one suspect, one missing) and two light reads. */
    r = dht(T0 + 1, 400, 200, 0);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = dht(T0 + 5, 500, 220, 0);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = dht(T0 + 9, 990, 990, CS370_FLAG_SUSPECT);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = dht(T0 + 11, 0, 0, CS370_FLAG_MISSING);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = light(T0 + 12, 10.0f, CS370_FLAG_FAKE);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = light(T0 + 13, 30.0f, CS370_FLAG_FAKE);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);

    /* First record of the next minute closes this one. */
    r = dht(T0 + 60, 410, 210, 0);
    n = rollup_acc_add(&a, &r, rows);
    CHECK(n == 3);
    if (n == 3) {
        CHECK(rows[0].metric == ROLLUP_RH && rows[1].metric == ROLLUP_TEMP &&
              rows[2].metric == ROLLUP_LUX);
        CHECK(rollup_row_valid(&rows[0]) && rollup_row_valid(&rows[1]) &&
              rollup_row_valid(&rows[2]));
        CHECK(rows[0].minute_s == T0);
        CHECK(rows[0].n_total == 4 && rows[0].n_used == 2 && rows[0].n_suspect == 1 &&
              rows[0].n_missing == 1 && rows[0].n_fake == 0);
        CHECK(fabsf(rows[0].min - 40.0f) < 1e-4f && fabsf(rows[0].max - 50.0f) < 1e-4f &&
              fabsf(rows[0].mean - 45.0f) < 1e-4f);
        CHECK(fabsf(rows[1].min - 20.0f) < 1e-4f && fabsf(rows[1].max - 22.0f) < 1e-4f &&
              fabsf(rows[1].mean - 21.0f) < 1e-4f);
        CHECK(rows[2].n_total == 2 && rows[2].n_used == 2 && rows[2].n_fake == 2);
        CHECK(fabsf(rows[2].min - 10.0f) < 1e-4f && fabsf(rows[2].max - 30.0f) < 1e-4f &&
              fabsf(rows[2].mean - 20.0f) < 1e-4f);
    }

    /* The open minute holds only the T0+60 DHT record: no light row. */
    n = rollup_acc_emit(&a, rows);
    CHECK(n == 2);
    if (n == 2) {
        CHECK(rows[0].minute_s == T0 + 60 && rows[0].metric == ROLLUP_RH);
        CHECK(rows[0].n_total == 1 && rows[0].n_fake == 0);
    }
    CHECK(rollup_acc_emit(&a, rows) == 0); /* closed again */

    /* A minute with only bad samples: counted, stats zero. */
    r = dht(T0 + 120, 0, 0, CS370_FLAG_MISSING);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    n = rollup_acc_emit(&a, rows);
    CHECK(n == 2);
    if (n == 2) {
        CHECK(rows[0].n_total == 1 && rows[0].n_used == 0 && rows[0].n_missing == 1);
        CHECK(rows[0].min == 0.0f && rows[0].max == 0.0f && rows[0].mean == 0.0f);
        CHECK(rollup_row_valid(&rows[0]));
    }

    /* A clock step backward closes the open minute and starts a new one. */
    r = light(T0 + 300, 5.0f, 0);
    CHECK(rollup_acc_add(&a, &r, rows) == 0);
    r = light(T0 + 100, 6.0f, 0);
    n = rollup_acc_add(&a, &r, rows);
    CHECK(n == 1);
    if (n == 1)
        CHECK(rows[0].minute_s == T0 + 300 && rows[0].metric == ROLLUP_LUX);
    n = rollup_acc_emit(&a, rows);
    CHECK(n == 1);
    if (n == 1)
        CHECK(rows[0].minute_s == T0 + 60);
}

static void test_acc_saturates(void)
{
    struct rollup_acc a;
    struct rollup_row rows[ROLLUP_METRIC_COUNT];
    struct cs370_record r = light(T0, 1.0f, 0);

    rollup_acc_init(&a);
    for (int i = 0; i < 70000; i++)
        rollup_acc_add(&a, &r, rows);
    CHECK(rollup_acc_emit(&a, rows) == 1);
    CHECK(rows[0].n_total == UINT16_MAX && rows[0].n_used == UINT16_MAX);
    CHECK(rollup_row_valid(&rows[0]));
}

/* -------------------------------------------------------------- day files */

static void test_day_names(void)
{
    char name[32];

    CHECK(rollup_day_name(T0, name, sizeof(name)) == 0);
    CHECK(strcmp(name, "roll-20260101.cs370r") == 0);
    CHECK(rollup_day_name(T0 + 86399, name, sizeof(name)) == 0);
    CHECK(strcmp(name, "roll-20260101.cs370r") == 0);
    CHECK(rollup_day_name(T0 + 86400, name, sizeof(name)) == 0);
    CHECK(strcmp(name, "roll-20260102.cs370r") == 0);
    CHECK(rollup_day_name(T0, name, 10) == -1 && errno == ENAMETOOLONG);

    CHECK(rollup_name_day("roll-19700101.cs370r") == 0);
    CHECK(rollup_name_day("roll-20260101.cs370r") == (int64_t)(T0 / 86400));
    CHECK(rollup_name_day("roll-20240229.cs370r") > 0);  /* leap day */
    CHECK(rollup_name_day("roll-20250229.cs370r") == -1); /* not a leap year */
    CHECK(rollup_name_day("roll-20260230.cs370r") == -1);
    CHECK(rollup_name_day("roll-20261301.cs370r") == -1);
    CHECK(rollup_name_day("roll-2026010.cs370r") == -1);
    CHECK(rollup_name_day("roll-20260101.cs370") == -1);
    CHECK(rollup_name_day("roll-2026010a.cs370r") == -1);
    CHECK(rollup_name_day("cursor") == -1);
    CHECK(rollup_name_day("") == -1);
}

static void test_append(void)
{
    struct rollup_row rows[2];
    char p[PATH_MAX];
    struct stat st;

    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < 2; i++) {
        rows[i].minute_s = T0 + 120;
        rows[i].metric = (uint8_t)i;
        rows[i].n_total = rows[i].n_used = 1;
        rollup_row_seal(&rows[i]);
    }
    CHECK(rollup_append(dir, rows, 0) == 0);
    CHECK(file_size("roll-20260101.cs370r") == -1); /* nothing written for n == 0 */
    CHECK(rollup_append(dir, rows, 2) == 0);
    CHECK(file_size("roll-20260101.cs370r") == 64);
    path_of(p, sizeof(p), "roll-20260101.cs370r");
    CHECK(stat(p, &st) == 0 && (st.st_mode & 0777) == 0644);
    CHECK(rollup_append(dir, rows, 1) == 0);
    CHECK(file_size("roll-20260101.cs370r") == 96);

    /* A torn tail from a crash is cut off before appending. */
    {
        int fd = open(p, O_WRONLY | O_APPEND);
        CHECK(fd >= 0);
        CHECK(write(fd, "xxxxx", 5) == 5);
        close(fd);
    }
    CHECK(file_size("roll-20260101.cs370r") == 101);
    CHECK(rollup_append(dir, rows, 1) == 0);
    CHECK(file_size("roll-20260101.cs370r") == 128);

    /* Rows from two days in one call are refused. */
    rows[1].minute_s = T0 + 86400 + 60;
    rollup_row_seal(&rows[1]);
    CHECK(rollup_append(dir, rows, 2) == -1 && errno == EINVAL);
    CHECK(file_size("roll-20260102.cs370r") == -1);

    remove_file("roll-20260101.cs370r");
}

/* -------------------------------------------------------------- retention */

static void test_retain_age(void)
{
    uint32_t now = T0 + 400u * 86400u + 3600; /* 2027-02-05 01:00 */

    make_day_file("roll-20260101.cs370r", 64); /* 400 days old */
    make_day_file("roll-20260105.cs370r", 64); /* 396 days old */
    make_day_file("roll-20260207.cs370r", 64); /* 363 days old: kept */
    make_day_file("roll-20270205.cs370r", 64); /* today: kept */
    make_day_file("cursor", 10);
    make_day_file("notes.txt", 10);

    CHECK(rollup_retain(dir, now, 365, UINT64_MAX) == 2);
    CHECK(file_size("roll-20260101.cs370r") == -1);
    CHECK(file_size("roll-20260105.cs370r") == -1);
    CHECK(file_size("roll-20260207.cs370r") == 64);
    CHECK(file_size("roll-20270205.cs370r") == 64);
    CHECK(file_size("cursor") == 10 && file_size("notes.txt") == 10);

    /* Exactly max_days old is deleted (days 365 or more before today). */
    make_day_file("roll-20260205.cs370r", 64);
    CHECK(rollup_retain(dir, now, 365, UINT64_MAX) == 1);
    CHECK(file_size("roll-20260205.cs370r") == -1);

    remove_file("roll-20260207.cs370r");
    remove_file("roll-20270205.cs370r");
    remove_file("cursor");
    remove_file("notes.txt");
}

static void test_retain_bytes(void)
{
    uint32_t now = T0 + 10u * 86400u; /* 2026-01-11 */

    make_day_file("roll-20260105.cs370r", 100);
    make_day_file("roll-20260108.cs370r", 100);
    make_day_file("roll-20260110.cs370r", 100);
    make_day_file("roll-20260111.cs370r", 100);
    make_day_file("roll-20260301.cs370r", 100); /* future: a wrong clock made it */
    make_day_file("roll-20260401.cs370r", 100); /* future, further out */

    /* 600 bytes, cap 350: the future files go first (furthest first), then
     * the oldest, until 300 remain. */
    CHECK(rollup_retain(dir, now, 365, 350) == 3);
    CHECK(file_size("roll-20260401.cs370r") == -1);
    CHECK(file_size("roll-20260301.cs370r") == -1);
    CHECK(file_size("roll-20260105.cs370r") == -1);
    CHECK(file_size("roll-20260108.cs370r") == 100);
    CHECK(file_size("roll-20260110.cs370r") == 100);
    CHECK(file_size("roll-20260111.cs370r") == 100);

    /* Under the cap already: nothing to do. */
    CHECK(rollup_retain(dir, now, 365, 300) == 0);

    /* A cap of zero removes everything. */
    CHECK(rollup_retain(dir, now, 365, 0) == 3);
    CHECK(file_size("roll-20260111.cs370r") == -1);

    CHECK(rollup_retain("/nonexistent-cs370-dir", now, 365, 0) == -1);
}

/* ----------------------------------------------------------------- cursor */

static void test_cursor(void)
{
    struct rollup_cursor c = {7, 3, 4096}, got;

    CHECK(rollup_cursor_load(dir, &got) == 0);
    CHECK(got.boot_id == 0 && got.index == 0 && got.offset == 0);

    CHECK(rollup_cursor_save(dir, &c) == 0);
    memset(&got, 0xff, sizeof(got));
    CHECK(rollup_cursor_load(dir, &got) == 0);
    CHECK(got.boot_id == 7 && got.index == 3 && got.offset == 4096);
    CHECK(file_size("cursor.tmp") == -1);

    write_bytes("cursor", "garbage\n", 8);
    CHECK(rollup_cursor_load(dir, &got) == -1 && errno == EINVAL);
    write_bytes("cursor", "1 2\n", 4);
    CHECK(rollup_cursor_load(dir, &got) == -1 && errno == EINVAL);
    write_bytes("cursor", "1 99999999999 5\n", 16);
    CHECK(rollup_cursor_load(dir, &got) == -1 && errno == EINVAL);
    write_bytes("cursor", "", 0);
    CHECK(rollup_cursor_load(dir, &got) == -1 && errno == EINVAL);

    CHECK(rollup_cursor_save(dir, &c) == 0); /* overwrites the garbage */
    CHECK(rollup_cursor_load(dir, &got) == 0 && got.boot_id == 7);
    remove_file("cursor");
}

/* --------------------------------------------------------------- segments */

static struct seglog_header seg_header(uint64_t boot_id)
{
    struct seglog_header h;

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, SEGLOG_MAGIC, sizeof(h.magic));
    h.boot_id = boot_id;
    h.boot_wall_s = T0;
    h.version = SEGLOG_VERSION;
    h.crc32 = crc32_of(&h, offsetof(struct seglog_header, crc32));
    return h;
}

/* Writes seg-<boot>-<index>.cs370 with a valid header and n light records
 * (seq 0..n-1 in wall_s), plus `extra` junk bytes at the end. */
static void make_segment(uint64_t boot, uint32_t index, int n, size_t extra)
{
    char name[64], p[PATH_MAX];
    struct seglog_header h = seg_header(boot);
    FILE *f;

    snprintf(name, sizeof(name), "seg-%" PRIu64 "-%" PRIu32 ".cs370", boot, index);
    path_of(p, sizeof(p), name);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (!f)
        return;
    CHECK(fwrite(&h, sizeof(h), 1, f) == 1);
    for (int i = 0; i < n; i++) {
        struct cs370_record r = light(T0 + (uint32_t)i, (float)i, 0);
        CHECK(fwrite(&r, sizeof(r), 1, f) == 1);
    }
    for (size_t i = 0; i < extra; i++)
        CHECK(fputc('z', f) == 'z');
    fclose(f);
}

static void test_segments(void)
{
    uint64_t nb = 0, off;
    uint32_t ni = 0, idx;
    struct cs370_record recs[8];
    char name[64];

    CHECK(rollup_parse_seg_name("seg-12-3.cs370", &nb, &ni) == 0 && nb == 12 && ni == 3);
    CHECK(rollup_parse_seg_name("seg-12-3.cs370r", &nb, &ni) == -1);
    CHECK(rollup_parse_seg_name("seg--3.cs370", &nb, &ni) == -1);
    CHECK(rollup_parse_seg_name("seg-12-.cs370", &nb, &ni) == -1);
    CHECK(rollup_parse_seg_name("boot_id", &nb, &ni) == -1);
    CHECK(rollup_parse_seg_name("seg-1-99999999999.cs370", &nb, &ni) == -1);

    CHECK(rollup_next_segment(dir, 0, 0, &nb, &ni) == 0); /* none yet */

    make_segment(2, 1, 0, 0);
    make_segment(2, 0, 0, 0);
    make_segment(10, 0, 0, 0);
    make_segment(1, 5, 0, 0);
    write_bytes("boot_id", "10\n", 3);

    CHECK(rollup_next_segment(dir, 0, 0, &nb, &ni) == 1 && nb == 1 && ni == 5);
    CHECK(rollup_next_segment(dir, 1, 5, &nb, &ni) == 1 && nb == 2 && ni == 0);
    CHECK(rollup_next_segment(dir, 2, 0, &nb, &ni) == 1 && nb == 2 && ni == 1);
    CHECK(rollup_next_segment(dir, 2, 1, &nb, &ni) == 1 && nb == 10 && ni == 0);
    CHECK(rollup_next_segment(dir, 10, 0, &nb, &ni) == 0);
    CHECK(rollup_next_segment("/nonexistent-cs370-dir", 0, 0, &nb, &ni) == -1);

    remove_file("seg-2-1.cs370");
    remove_file("seg-2-0.cs370");
    remove_file("seg-10-0.cs370");
    remove_file("seg-1-5.cs370");
    remove_file("boot_id");

    /* Reading: header skipped, records returned in batches, partial tail kept back. */
    make_segment(3, 0, 5, 7); /* 5 records and 7 junk bytes */
    off = 0;
    CHECK(rollup_read_records(dir, 3, 0, &off, recs, 3) == 3);
    CHECK(off == 32 + 3 * 32);
    CHECK(cs370_record_valid(&recs[0]) && recs[0].wall_s == T0 && recs[2].wall_s == T0 + 2);
    CHECK(rollup_read_records(dir, 3, 0, &off, recs, 8) == 2); /* the junk is not a record */
    CHECK(off == 32 + 5 * 32);
    CHECK(recs[0].wall_s == T0 + 3 && recs[1].wall_s == T0 + 4);
    CHECK(rollup_read_records(dir, 3, 0, &off, recs, 8) == 0);
    CHECK(off == 32 + 5 * 32);

    /* The store finishes the partial record: it is picked up from where we were. */
    {
        char p[PATH_MAX];
        struct cs370_record r = light(T0 + 5, 5.0f, 0);
        int fd;

        path_of(p, sizeof(p), "seg-3-0.cs370");
        CHECK(truncate(p, 32 + 5 * 32) == 0);
        fd = open(p, O_WRONLY | O_APPEND);
        CHECK(fd >= 0);
        CHECK(write(fd, &r, sizeof(r)) == (ssize_t)sizeof(r));
        close(fd);
        CHECK(rollup_read_records(dir, 3, 0, &off, recs, 8) == 1);
        CHECK(recs[0].wall_s == T0 + 5);
    }

    /* A misaligned offset, a missing segment, a short header, and a bad header. */
    off = 33;
    CHECK(rollup_read_records(dir, 3, 0, &off, recs, 8) == -1 && errno == EINVAL);
    off = 0;
    CHECK(rollup_read_records(dir, 99, 0, &off, recs, 8) == -1 && errno == ENOENT);
    write_bytes("seg-4-0.cs370", "CS370SEG", 8);
    CHECK(rollup_read_records(dir, 4, 0, &off, recs, 8) == 0 && off == 0);
    {
        struct seglog_header h = seg_header(5);
        h.version = 99; /* CRC now wrong too */
        write_bytes("seg-5-0.cs370", &h, sizeof(h));
        CHECK(rollup_read_records(dir, 5, 0, &off, recs, 8) == -1 && errno == EINVAL);
        h = seg_header(6);
        h.magic[0] = 'X';
        write_bytes("seg-6-0.cs370", &h, sizeof(h));
        CHECK(rollup_read_records(dir, 6, 0, &off, recs, 8) == -1 && errno == EINVAL);
    }

    /* Header only: zero records, offset moves past the header. */
    make_segment(7, 0, 0, 0);
    off = 0;
    CHECK(rollup_read_records(dir, 7, 0, &off, recs, 8) == 0);
    CHECK(off == 32);

    for (idx = 0; idx < 8; idx++) {
        snprintf(name, sizeof(name), "seg-%u-0.cs370", idx);
        remove_file(name);
    }
}

int main(void)
{
    char cmd[PATH_MAX + 16];

    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }
    test_row();
    test_acc();
    test_acc_saturates();
    test_day_names();
    test_append();
    test_retain_age();
    test_retain_bytes();
    test_cursor();
    test_segments();

    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    if (system(cmd) != 0)
        fprintf(stderr, "warning: could not remove %s\n", dir);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("test_rollup: all passed\n");
    return 0;
}
