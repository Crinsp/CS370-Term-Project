/*
 * Unit tests for the store's segment log: boot_id counter, segment header,
 * the 13-record / 5 s fdatasync batch, and the stop-for-good failure policy.
 * Disk full is simulated with /dev/full (every write fails ENOSPC) and a
 * write torn mid-record with RLIMIT_FSIZE (the kernel writes up to the limit,
 * then the rest fails EFBIG).
 */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include "record.h"
#include "seglog.h"

static int failures;

#define CHECK(cond)                                                   \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                               \
        }                                                             \
    } while (0)

#define SEC 1000000000ull

static char dir[] = "/tmp/cs370-test-seglog-XXXXXX";

static struct cs370_record rec(uint32_t seq)
{
    struct cs370_record r;
    memset(&r, 0, sizeof(r));
    r.mono_ns = 1000000000ull + seq;
    r.seq = seq;
    r.lux = (float)seq;
    r.source = CS370_SOURCE_LIGHT;
    r.flags = CS370_FLAG_FAKE;
    cs370_record_seal(&r);
    return r;
}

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

static void write_file(const char *name, const char *body)
{
    char p[PATH_MAX];
    FILE *f;

    path_of(p, sizeof(p), name);
    f = fopen(p, "w");
    CHECK(f != NULL);
    if (f) {
        fputs(body, f);
        fclose(f);
    }
}

static void remove_file(const char *name)
{
    char p[PATH_MAX];

    path_of(p, sizeof(p), name);
    unlink(p);
}

/* Backdates (or forward-dates) a file's mtime, the "injected clock" for
 * retention tests: it lets a test pick an arbitrary "now" and set each
 * file's age relative to it, with no real waiting. */
static void set_mtime(const char *name, time_t t)
{
    char p[PATH_MAX];
    struct utimbuf tb = {t, t};

    path_of(p, sizeof(p), name);
    CHECK(utime(p, &tb) == 0);
}

/* Reads the whole file into a malloc'd buffer (caller frees); *len is its
 * size, 0 and NULL if it does not exist. */
static unsigned char *read_whole(const char *name, size_t *len)
{
    char p[PATH_MAX];
    struct stat st;
    unsigned char *buf;
    FILE *f;

    path_of(p, sizeof(p), name);
    if (stat(p, &st) != 0) {
        *len = 0;
        return NULL;
    }
    buf = malloc((size_t)st.st_size ? (size_t)st.st_size : 1);
    CHECK(buf != NULL);
    f = fopen(p, "rb");
    CHECK(f != NULL);
    if (f) {
        CHECK(st.st_size == 0 || fread(buf, 1, (size_t)st.st_size, f) == (size_t)st.st_size);
        fclose(f);
    }
    *len = (size_t)st.st_size;
    return buf;
}

static void write_whole(const char *name, const unsigned char *buf, size_t len)
{
    char p[PATH_MAX];
    FILE *f;

    path_of(p, sizeof(p), name);
    f = fopen(p, "wb");
    CHECK(f != NULL);
    if (f) {
        CHECK(len == 0 || fwrite(buf, 1, len, f) == len);
        fclose(f);
    }
}

/* Builds <dir>/seg-<id>-0.cs370 with n valid, synced records and closes it. */
static void build_segment(uint64_t id, uint32_t n, char *name, size_t name_len)
{
    struct seglog l;

    CHECK(seglog_open(&l, dir, id, 0, name, name_len) == 0);
    for (uint32_t i = 0; i < n; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    CHECK(seglog_sync(&l) == 0);
    CHECK(seglog_close(&l) == 0);
}

/* Counter starts at 1, persists, and a corrupt file is refused untouched. */
static void test_boot_id(void)
{
    uint64_t id = 0;
    char p[PATH_MAX], buf[32] = {0};
    FILE *f;

    CHECK(seglog_next_boot_id(dir, &id) == 0 && id == 1);
    CHECK(seglog_next_boot_id(dir, &id) == 0 && id == 2);
    path_of(p, sizeof(p), "boot_id");
    f = fopen(p, "r");
    CHECK(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "2\n") == 0);
    if (f)
        fclose(f);
    CHECK(file_size("boot_id.tmp") == -1);

    write_file("boot_id", "41\n");
    CHECK(seglog_next_boot_id(dir, &id) == 0 && id == 42);

    const char *bad[] = {"", "x", "-1\n", "12abc", "7\n\n",
                         "18446744073709551615\n" /* +1 would wrap */};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        write_file("boot_id", bad[i]);
        id = 99;
        errno = 0;
        CHECK(seglog_next_boot_id(dir, &id) == -1 && errno == EINVAL && id == 99);
    }
    remove_file("boot_id");
}

/* Header contents, batch sync by count and by age, read back on close. */
static void test_append_and_sync(void)
{
    struct seglog l;
    struct seglog_header h;
    struct cs370_record got;
    char name[64], p[PATH_MAX];
    uint64_t t0 = 100 * SEC;

    CHECK(seglog_open(&l, dir, 7, 1761600000u, name, sizeof(name)) == 0);
    CHECK(strcmp(name, "seg-7-0.cs370") == 0);
    CHECK(l.size == (off_t)sizeof(h) && l.state == SEGLOG_OK);
    CHECK(seglog_sync_deadline(&l) == UINT64_MAX);

    /* 12 records stay pending; the 13th triggers the fdatasync. */
    for (uint32_t i = 0; i < SEGLOG_SYNC_EVERY - 1; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, t0 + i) == 0);
    }
    CHECK(l.unsynced == SEGLOG_SYNC_EVERY - 1);
    CHECK(seglog_sync_deadline(&l) == t0 + SEGLOG_SYNC_NS); /* from the oldest */
    struct cs370_record r13 = rec(SEGLOG_SYNC_EVERY - 1);
    CHECK(seglog_append(&l, &r13, t0 + 20) == 0);
    CHECK(l.unsynced == 0);
    CHECK(!seglog_sync_due(&l, t0 + 60 * SEC));

    /* One more is due exactly 5 s after it was written. */
    struct cs370_record r14 = rec(SEGLOG_SYNC_EVERY);
    CHECK(seglog_append(&l, &r14, t0 + 30 * SEC) == 0);
    CHECK(!seglog_sync_due(&l, t0 + 30 * SEC + SEGLOG_SYNC_NS - 1));
    CHECK(seglog_sync_due(&l, t0 + 30 * SEC + SEGLOG_SYNC_NS));
    CHECK(seglog_sync(&l) == 0 && l.unsynced == 0);
    CHECK(l.appended == SEGLOG_SYNC_EVERY + 1);
    CHECK(seglog_close(&l) == 0 && l.fd == -1);
    CHECK(seglog_close(&l) == 0); /* second close is harmless */

    CHECK(file_size(name) == (off_t)(sizeof(h) + (SEGLOG_SYNC_EVERY + 1) * sizeof(got)));
    path_of(p, sizeof(p), name);
    FILE *f = fopen(p, "rb");
    CHECK(f && fread(&h, sizeof(h), 1, f) == 1);
    CHECK(memcmp(h.magic, SEGLOG_MAGIC, 8) == 0);
    CHECK(h.boot_id == 7 && h.boot_wall_s == 1761600000u && h.version == SEGLOG_VERSION);
    CHECK(h.crc32 == crc32_of(&h, offsetof(struct seglog_header, crc32)));
    for (uint32_t i = 0; f && i <= SEGLOG_SYNC_EVERY; i++) {
        struct cs370_record want = rec(i);
        CHECK(fread(&got, sizeof(got), 1, f) == 1 && memcmp(&got, &want, sizeof(got)) == 0);
    }
    if (f)
        fclose(f);

    /* The same boot_id never reopens (and so never overwrites) a segment.
     * Any create failure, not just ENOSPC, now marks the log stopped. */
    errno = 0;
    CHECK(seglog_open(&l, dir, 7, 0, NULL, 0) == -1 && errno == EEXIST);
    CHECK(l.state == SEGLOG_FAILED && l.fd == -1);
    CHECK(file_size(name) == (off_t)(sizeof(h) + (SEGLOG_SYNC_EVERY + 1) * sizeof(got)));
    remove_file(name);
}

/* ENOSPC stops the log for good; later appends are refused, close is clean. */
static void test_enospc(void)
{
    struct seglog l;
    struct cs370_record r = rec(1);
    int fd = open("/dev/full", O_WRONLY | O_APPEND | O_CLOEXEC);

    CHECK(fd >= 0);
    if (fd < 0)
        return;
    seglog_init(&l);
    CHECK(seglog_attach(&l, fd) == 0);
    errno = 0;
    CHECK(seglog_append(&l, &r, 0) == -1 && errno == ENOSPC);
    CHECK(l.state == SEGLOG_FULL && l.err == ENOSPC);
    CHECK(strcmp(seglog_state_name(l.state), "enospc") == 0);
    errno = 0;
    CHECK(seglog_append(&l, &r, 1) == -1 && errno == ENOSPC);
    CHECK(l.appended == 0 && l.unsynced == 0);
    CHECK(seglog_sync_deadline(&l) == UINT64_MAX);
    CHECK(seglog_close(&l) == 0);
}

/* A non-ENOSPC write error stops the log as FAILED. */
static void test_write_error(void)
{
    struct seglog l;
    struct cs370_record r = rec(1);
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC); /* write -> EBADF */

    CHECK(fd >= 0);
    if (fd < 0)
        return;
    seglog_init(&l);
    CHECK(seglog_attach(&l, fd) == 0);
    CHECK(seglog_append(&l, &r, 0) == -1 && errno == EBADF);
    CHECK(l.state == SEGLOG_FAILED && l.err == EBADF);
    CHECK(seglog_append(&l, &r, 0) == -1);
    CHECK(seglog_close(&l) == 0);
}

/* A record torn by a short write is cut back off: the file stays
 * header + whole records, and the records before it were synced. */
static void test_torn_write(void)
{
    struct seglog l;
    struct rlimit old, lim;
    char name[64];
    off_t whole = (off_t)(sizeof(struct seglog_header) + 2 * sizeof(struct cs370_record));
    struct cs370_record r;

    CHECK(seglog_open(&l, dir, 9, 0, name, sizeof(name)) == 0);
    for (uint32_t i = 0; i < 2; i++) {
        r = rec(i);
        CHECK(seglog_append(&l, &r, 0) == 0);
    }
    CHECK(l.unsynced == 2);

    CHECK(getrlimit(RLIMIT_FSIZE, &old) == 0);
    lim = old;
    lim.rlim_cur = (rlim_t)whole + 16; /* half of the next record fits */
    signal(SIGXFSZ, SIG_IGN);
    CHECK(setrlimit(RLIMIT_FSIZE, &lim) == 0);
    r = rec(2);
    errno = 0;
    CHECK(seglog_append(&l, &r, 0) == -1 && errno == EFBIG);
    CHECK(setrlimit(RLIMIT_FSIZE, &old) == 0);
    signal(SIGXFSZ, SIG_DFL);

    CHECK(l.state == SEGLOG_FAILED && l.err == EFBIG);
    CHECK(l.unsynced == 0); /* the two good records got their fdatasync */
    CHECK(l.size == whole && file_size(name) == whole);
    CHECK(seglog_close(&l) == 0);
    remove_file(name);
}

/* No previous segment (first boot ever, or the prior boot never created
 * one) is a no-op, not an error. */
static void test_recover_no_segment(void)
{
    CHECK(seglog_recover(dir, 1) == 0);
    CHECK(file_size("seg-1-0.cs370") == -1);
}

/* Truncating a known-good segment at every byte offset never leaves a
 * corrupt or partial record after recovery: what remains is always header
 * plus exactly as many whole records as fully fit in the cut, byte-identical
 * to the original, so every record before the cut survives untouched. */
static void test_recover_every_offset(void)
{
    const uint32_t n = 5;
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    char name[64];
    unsigned char *whole;
    size_t len;

    build_segment(21, n, name, sizeof(name));
    whole = read_whole(name, &len);
    CHECK(whole != NULL && len == hdr + (size_t)n * rsz);

    for (size_t cut = 0; whole && cut <= len; cut++) {
        unsigned char *got;
        size_t got_len;

        write_whole(name, whole, cut);
        CHECK(seglog_recover(dir, 21) == 0);
        got = read_whole(name, &got_len);

        if (cut < hdr) {
            /* No reliable header: left exactly as found. */
            CHECK(got_len == cut);
        } else {
            size_t full_records = (cut - hdr) / rsz;
            CHECK(got_len == hdr + full_records * rsz);
        }
        CHECK(got_len <= cut);
        CHECK(got == NULL || memcmp(got, whole, got_len) == 0);
        free(got);
    }
    free(whole);
    remove_file(name);
}

/* CRC-32 detects every single-bit error, so flipping each bit of the tail
 * record in turn (rather than sampling at random) deterministically proves
 * recovery always finds and truncates it, leaving the records before it. */
static void test_recover_bit_flip(void)
{
    const uint32_t n = 4;
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    char name[64];
    unsigned char *whole;
    size_t len, last_off;

    build_segment(22, n, name, sizeof(name));
    whole = read_whole(name, &len);
    CHECK(whole != NULL && len == hdr + (size_t)n * rsz);
    last_off = hdr + (size_t)(n - 1) * rsz;

    for (size_t byte = 0; whole && byte < rsz; byte++) {
        for (int bit = 0; bit < 8; bit++) {
            unsigned char *mut = malloc(len);
            CHECK(mut != NULL);
            if (!mut)
                continue;
            memcpy(mut, whole, len);
            mut[last_off + byte] ^= (unsigned char)(1u << bit);
            write_whole(name, mut, len);
            free(mut);

            CHECK(seglog_recover(dir, 22) == 0);
            CHECK(file_size(name) == (off_t)(hdr + (size_t)(n - 1) * rsz));
        }
    }
    free(whole);
    remove_file(name);
}

/* A corrupt record in the middle truncates everything from there on, even
 * though the records after it individually still have valid CRCs: recovery
 * stops at the first bad record, as documented, rather than skipping it and
 * keeping the good ones that follow. */
static void test_recover_middle_corruption(void)
{
    const uint32_t n = 6, bad_index = 2;
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    char name[64];
    unsigned char *whole, *got;
    size_t len, bad_off, got_len;

    build_segment(23, n, name, sizeof(name));
    whole = read_whole(name, &len);
    CHECK(whole != NULL && len == hdr + (size_t)n * rsz);
    if (!whole)
        return;

    bad_off = hdr + (size_t)bad_index * rsz;
    whole[bad_off] ^= 0xFF; /* only record 2 is touched; 3..5 stay intact */
    write_whole(name, whole, len);

    CHECK(seglog_recover(dir, 23) == 0);
    CHECK(file_size(name) == (off_t)(hdr + (size_t)bad_index * rsz));
    got = read_whole(name, &got_len);
    CHECK(got_len == hdr + (size_t)bad_index * rsz);
    CHECK(got == NULL || memcmp(got, whole, got_len) == 0); /* records 0,1 intact */
    free(got);
    free(whole);
    remove_file(name);
}

/* A header that fails its own magic, version or CRC check is left
 * completely untouched: with no reliable record boundary to start from,
 * scanning past it risks cutting good data instead of protecting it. */
static void test_recover_bad_header(void)
{
    struct corruption {
        size_t off;
        const char *what;
    } cases[] = {
        {0, "magic"},
        {offsetof(struct seglog_header, version), "version"},
        {offsetof(struct seglog_header, crc32), "header crc"},
    };
    const uint32_t n = 3;
    char name[64];
    unsigned char *whole;
    size_t len;

    build_segment(24, n, name, sizeof(name));
    whole = read_whole(name, &len);
    CHECK(whole != NULL);
    if (!whole)
        return;

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned char *mut = malloc(len);
        unsigned char *got;
        size_t got_len;

        CHECK(mut != NULL);
        if (!mut)
            continue;
        memcpy(mut, whole, len);
        mut[cases[i].off] ^= 0xFF;
        write_whole(name, mut, len);

        CHECK(seglog_recover(dir, 24) == 0);
        got = read_whole(name, &got_len);
        CHECK(got_len == len);
        CHECK(got == NULL || memcmp(got, mut, len) == 0); /* left exactly as found */
        if (got_len != len)
            fprintf(stderr, "  bad header case: %s\n", cases[i].what);
        free(got);
        free(mut);
    }
    free(whole);
    remove_file(name);
}

/* A syscall failure (here: the segment's path is a directory, so open()
 * fails EISDIR) returns -1 and leaves whatever is there untouched. */
static void test_recover_open_failure(void)
{
    char name[64], p[PATH_MAX];
    struct stat st;

    snprintf(name, sizeof(name), "seg-25-0.cs370");
    path_of(p, sizeof(p), name);
    CHECK(mkdir(p, 0700) == 0);

    errno = 0;
    CHECK(seglog_recover(dir, 25) == -1 && errno == EISDIR);
    CHECK(stat(p, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(rmdir(p) == 0);
}

/* seglog_should_rotate() only fires at or past max_bytes, and never while
 * the log has already stopped. */
static void test_should_rotate(void)
{
    struct seglog l;
    char name[64];
    off_t sz;

    CHECK(seglog_open(&l, dir, 40, 0, name, sizeof(name)) == 0);
    CHECK(!seglog_should_rotate(&l, l.size + 1));
    for (uint32_t i = 0; i < 2; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    sz = l.size;
    CHECK(!seglog_should_rotate(&l, sz + 1));
    CHECK(seglog_should_rotate(&l, sz));
    CHECK(seglog_should_rotate(&l, sz - 1));
    CHECK(seglog_close(&l) == 0);
    remove_file(name);
}

/* A rotation failure for any reason, not just ENOSPC, must leave the log
 * visibly stopped rather than reporting state=ok with a dead fd: a
 * directory sitting where the next segment should go makes the create
 * fail EEXIST (not ENOSPC), and seglog_rotate() must still mark it. */
static void test_rotate_failure_marks_stopped(void)
{
    struct seglog l;
    struct cs370_record r = rec(0);
    char name0[64], blocker[PATH_MAX];

    CHECK(seglog_open(&l, dir, 60, 0, name0, sizeof(name0)) == 0);
    path_of(blocker, sizeof(blocker), "seg-60-1.cs370");
    CHECK(mkdir(blocker, 0700) == 0); /* makes the next index's create() fail */

    errno = 0;
    CHECK(seglog_rotate(&l, dir, 0, NULL, 0) == -1 && errno == EEXIST);
    CHECK(l.fd == -1);
    CHECK(l.state == SEGLOG_FAILED); /* not SEGLOG_OK: stop() ran either way */
    CHECK(!seglog_should_rotate(&l, 0));
    CHECK(seglog_append(&l, &r, 0) == -1); /* refused, not silently dropped */

    CHECK(rmdir(blocker) == 0);
    remove_file(name0);
}

/* The same, but the failure is in seglog_close() itself (the fd a rotation
 * closes on its way to the next segment), not in opening the new one.
 * Closing the real fd out from under seglog_close() makes its own close()
 * fail EBADF, the same way a double-close would. */
static void test_rotate_close_failure_marks_stopped(void)
{
    struct seglog l;
    struct cs370_record r = rec(0);
    char name0[64];

    CHECK(seglog_open(&l, dir, 61, 0, name0, sizeof(name0)) == 0);
    CHECK(close(l.fd) == 0); /* seglog_close()'s own close() now fails EBADF */

    errno = 0;
    CHECK(seglog_rotate(&l, dir, 0, NULL, 0) == -1 && errno == EBADF);
    CHECK(l.fd == -1);
    CHECK(l.state == SEGLOG_FAILED);
    CHECK(!seglog_should_rotate(&l, 0));
    CHECK(seglog_append(&l, &r, 0) == -1);

    remove_file(name0);
}

/* Rotation closes the current segment (fully synced) and opens the next
 * index under the same boot_id; appended stays cumulative across it, since
 * it counts records for the boot, not the file. */
static void test_rotate(void)
{
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    struct seglog l;
    struct seglog_header h;
    char name0[64], name1[64], p[PATH_MAX];
    FILE *f;

    CHECK(seglog_open(&l, dir, 50, 11, name0, sizeof(name0)) == 0);
    CHECK(strcmp(name0, "seg-50-0.cs370") == 0);
    for (uint32_t i = 0; i < 3; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    CHECK(l.appended == 3);

    CHECK(seglog_rotate(&l, dir, 22, name1, sizeof(name1)) == 0);
    CHECK(strcmp(name1, "seg-50-1.cs370") == 0);
    CHECK(l.boot_id == 50 && l.index == 1);
    CHECK(l.size == (off_t)hdr); /* fresh file: header only */
    CHECK(l.appended == 3);      /* cumulative, not reset by rotation */
    CHECK(l.unsynced == 0 && l.state == SEGLOG_OK);

    for (uint32_t i = 3; i < 5; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    CHECK(l.appended == 5);
    CHECK(seglog_close(&l) == 0);

    CHECK(file_size(name0) == (off_t)(hdr + 3 * rsz));
    CHECK(file_size(name1) == (off_t)(hdr + 2 * rsz));

    path_of(p, sizeof(p), name1);
    f = fopen(p, "rb");
    CHECK(f != NULL && fread(&h, sizeof(h), 1, f) == 1);
    CHECK(h.boot_id == 50 && h.boot_wall_s == 22);
    CHECK(h.crc32 == crc32_of(&h, offsetof(struct seglog_header, crc32)));
    if (f)
        fclose(f);

    remove_file(name0);
    remove_file(name1);
}

/* Several rotations in a row keep walking the index forward under the same
 * boot_id, and appended keeps accumulating across every one of them. */
static void test_rotate_sequence(void)
{
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    struct seglog l;
    char names[4][64];

    CHECK(seglog_open(&l, dir, 60, 0, names[0], sizeof(names[0])) == 0);
    for (int step = 1; step < 4; step++) {
        struct cs370_record r = rec((uint32_t)step);
        CHECK(seglog_append(&l, &r, 0) == 0);
        CHECK(seglog_rotate(&l, dir, 0, names[step], sizeof(names[step])) == 0);
        CHECK(l.index == (uint32_t)step);
    }
    CHECK(l.appended == 3);
    CHECK(seglog_close(&l) == 0);

    for (int step = 0; step < 4; step++) {
        char want[64];

        snprintf(want, sizeof(want), "seg-60-%d.cs370", step);
        CHECK(strcmp(names[step], want) == 0);
    }
    CHECK(file_size(names[0]) == (off_t)(hdr + rsz));
    CHECK(file_size(names[3]) == (off_t)hdr); /* the last one: no records appended yet */

    for (int step = 0; step < 4; step++)
        remove_file(names[step]);
}

/* Once rotation exists, only the *last* segment of a boot can have a torn
 * tail: recovery must find it by scanning for the highest index, not by
 * assuming index 0. */
static void test_recover_after_rotation(void)
{
    const size_t hdr = sizeof(struct seglog_header), rsz = sizeof(struct cs370_record);
    struct seglog l;
    char name0[64], name1[64];
    unsigned char *whole1;
    size_t len1;

    CHECK(seglog_open(&l, dir, 30, 0, name0, sizeof(name0)) == 0);
    for (uint32_t i = 0; i < 3; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    CHECK(seglog_sync(&l) == 0);
    CHECK(seglog_rotate(&l, dir, 0, name1, sizeof(name1)) == 0);
    for (uint32_t i = 3; i < 6; i++) {
        struct cs370_record r = rec(i);
        CHECK(seglog_append(&l, &r, i) == 0);
    }
    CHECK(seglog_close(&l) == 0);

    whole1 = read_whole(name1, &len1);
    CHECK(whole1 != NULL && len1 == hdr + 3 * rsz);
    if (whole1) {
        write_whole(name1, whole1, len1 - 5); /* torn tail: the last record is cut */
        free(whole1);
    }

    CHECK(seglog_recover(dir, 30) == 0);
    CHECK(file_size(name0) == (off_t)(hdr + 3 * rsz)); /* index 0: untouched */
    CHECK(file_size(name1) == (off_t)(hdr + 2 * rsz)); /* index 1: torn record gone */

    remove_file(name0);
    remove_file(name1);
}

/* Segments older than max_age_s (by mtime, as of the injected now_wall_s)
 * are deleted; newer ones survive. */
static void test_retain_by_age(void)
{
    const uint64_t now = 1700000000ull, max_age = 14ull * 24 * 3600;
    char old_name[64], new_name[64];

    build_segment(70, 1, old_name, sizeof(old_name));
    build_segment(71, 1, new_name, sizeof(new_name));
    set_mtime(old_name, (time_t)(now - max_age - 1));
    set_mtime(new_name, (time_t)(now - max_age + 1));

    CHECK(seglog_retain(dir, now, max_age, NULL) == 0);
    CHECK(file_size(old_name) == -1);
    CHECK(file_size(new_name) > 0);

    remove_file(new_name);
}

/* age == max_age_s (exactly at the boundary) is treated as "at or past
 * retention" and deleted, not kept one more instant. */
static void test_retain_boundary_exact(void)
{
    const uint64_t now = 1700000000ull, max_age = 1000ull;
    char name[64];

    build_segment(72, 1, name, sizeof(name));
    set_mtime(name, (time_t)(now - max_age));

    CHECK(seglog_retain(dir, now, max_age, NULL) == 0);
    CHECK(file_size(name) == -1);
}

/* The segment currently being written to is never deleted, no matter how
 * old its mtime claims to be. */
static void test_retain_keeps_active(void)
{
    const uint64_t now = 1700000000ull, max_age = 1000ull;
    char name[64];

    build_segment(73, 1, name, sizeof(name));
    set_mtime(name, (time_t)(now - max_age - 100));

    CHECK(seglog_retain(dir, now, max_age, name) == 0);
    CHECK(file_size(name) > 0);

    remove_file(name);
}

/* A file that doesn't match seg-<id>-<n>.cs370 exactly is never touched,
 * however old it is. max_age_s = 0 is deliberately the most aggressive
 * threshold possible (everything that *is* recognized gets deleted), so
 * these surviving is proof they were never recognized, not that they
 * happened to be new enough. */
static void test_retain_ignores_non_segment_files(void)
{
    const uint64_t now = 1700000000ull;
    static const char *names[] = {
        "boot_id", "boot_id.tmp", "notaseg.txt",
        "seg-abc-0.cs370", "seg-1-x.cs370", "seg-1-0.txt",
    };

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        write_file(names[i], "x");
        set_mtime(names[i], (time_t)(now - 1000000));
    }

    CHECK(seglog_retain(dir, now, 0, NULL) == 0);

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        CHECK(file_size(names[i]) > 0);
        remove_file(names[i]);
    }
}

/* A directory that could not even be opened is the only case that fails
 * the whole sweep outright. */
static void test_retain_opendir_failure(void)
{
    errno = 0;
    CHECK(seglog_retain("/nonexistent-cs370-dir-for-test-seglog", 0, 0, NULL) == -1);
}

/* unlink() failing on one file (here: it is actually a directory, so
 * EISDIR) is logged and returns -1, but does not stop or crash the sweep,
 * and leaves that entry exactly as found. */
static void test_retain_unlink_failure(void)
{
    const uint64_t now = 1700000000ull;
    char name[] = "seg-99-0.cs370", p[PATH_MAX];
    struct stat st;

    path_of(p, sizeof(p), name);
    CHECK(mkdir(p, 0700) == 0);
    set_mtime(name, (time_t)(now - 1000000));

    CHECK(seglog_retain(dir, now, 0, NULL) == -1);
    CHECK(stat(p, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(rmdir(p) == 0);
}

int main(void)
{
    if (!mkdtemp(dir)) {
        perror("mkdtemp");
        return 1;
    }

    test_boot_id();
    test_append_and_sync();
    test_enospc();
    test_write_error();
    test_torn_write();
    test_recover_no_segment();
    test_recover_every_offset();
    test_recover_bit_flip();
    test_recover_middle_corruption();
    test_recover_bad_header();
    test_recover_open_failure();
    test_should_rotate();
    test_rotate_failure_marks_stopped();
    test_rotate_close_failure_marks_stopped();
    test_rotate();
    test_rotate_sequence();
    test_recover_after_rotation();
    test_retain_by_age();
    test_retain_boundary_exact();
    test_retain_keeps_active();
    test_retain_ignores_non_segment_files();
    test_retain_opendir_failure();
    test_retain_unlink_failure();

    if (rmdir(dir) != 0)
        perror("rmdir test dir");
    if (failures == 0)
        puts("test_seglog: ok");
    return failures ? 1 : 0;
}
