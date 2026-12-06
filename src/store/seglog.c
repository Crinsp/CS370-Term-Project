#include "seglog.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BOOT_ID_FILE "boot_id"
#define BOOT_ID_TMP  "boot_id.tmp"

/* Writes "<dir>/<name>" into buf; ENAMETOOLONG if it does not fit. */
static int join(char *buf, size_t len, const char *dir, const char *name)
{
    int n = snprintf(buf, len, "%s/%s", dir, name);

    if (n < 0 || (size_t)n >= len) {
        errno = ENAMETOOLONG;
        fprintf(stderr, "store: path %s/%s: %s\n", dir, name, strerror(errno));
        return -1;
    }
    return 0;
}

/* Closes fd, logging a failure; errno is preserved for the caller. */
static void close_quiet(int fd, const char *what)
{
    int e = errno;

    if (fd >= 0 && close(fd) != 0)
        fprintf(stderr, "store: close %s: %s\n", what, strerror(errno));
    errno = e;
}

/* write() until len bytes are out, retrying EINTR. *done is how many bytes
 * reached the file, also on failure. */
static int write_all(int fd, const void *buf, size_t len, size_t *done)
{
    const unsigned char *p = buf;

    *done = 0;
    while (*done < len) {
        ssize_t n = write(fd, p + *done, len - *done);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        *done += (size_t)n;
    }
    return 0;
}

/* fsync on a directory, so a create or rename inside it is durable. */
static int fsync_dir(const char *dir)
{
    int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0) {
        fprintf(stderr, "store: open dir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    if (fsync(fd) != 0) {
        fprintf(stderr, "store: fsync dir %s: %s\n", dir, strerror(errno));
        close_quiet(fd, dir);
        return -1;
    }
    if (close(fd) != 0) {
        fprintf(stderr, "store: close dir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    return 0;
}

/* Stops the log for good after error e from `what` and logs it once. After a
 * failed write (not a failed fdatasync, which must never be retried), the
 * records written before it get one fdatasync so they are not lost too. */
static void stop(struct seglog *l, int e, const char *what, int sync_earlier)
{
    l->state = e == ENOSPC ? SEGLOG_FULL : SEGLOG_FAILED;
    l->err = e;
    if (e == ENOSPC)
        fprintf(stderr, "store ENOSPC: %s failed, appends stopped\n", what);
    else
        fprintf(stderr, "store write error: %s: %s, appends stopped\n", what, strerror(e));

    if (sync_earlier && l->fd >= 0 && l->unsynced) {
        if (fdatasync(l->fd) == 0)
            l->unsynced = 0;
        else
            fprintf(stderr, "store: fdatasync after %s: %s, unsynced=%u may be lost\n",
                    what, strerror(errno), l->unsynced);
    }
    errno = e;
}

void seglog_init(struct seglog *l)
{
    memset(l, 0, sizeof(*l));
    l->fd = -1;
    l->state = SEGLOG_OK;
}

const char *seglog_state_name(enum seglog_state s)
{
    switch (s) {
    case SEGLOG_OK:
        return "ok";
    case SEGLOG_FULL:
        return "enospc";
    case SEGLOG_FAILED:
        return "failed";
    }
    return "?";
}

/* Parses the boot_id file body: decimal digits, optionally one '\n'. */
static int parse_boot_id(const char *s, uint64_t *out)
{
    char *end;

    if (*s < '0' || *s > '9')
        return -1;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || (*end != '\0' && strcmp(end, "\n") != 0) || v == UINT64_MAX)
        return -1;
    *out = v;
    return 0;
}

int seglog_next_boot_id(const char *dir, uint64_t *out)
{
    char path[PATH_MAX], tmp[PATH_MAX], buf[32];
    uint64_t cur = 0;
    size_t done;
    ssize_t n;
    int fd = -1, made_tmp = 0, e;

    if (join(path, sizeof(path), dir, BOOT_ID_FILE) != 0 ||
        join(tmp, sizeof(tmp), dir, BOOT_ID_TMP) != 0)
        return -1;

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno != ENOENT) {
        fprintf(stderr, "store: open %s: %s\n", path, strerror(errno));
        goto fail;
    }
    if (fd >= 0) {
        do
            n = read(fd, buf, sizeof(buf) - 1);
        while (n < 0 && errno == EINTR);
        if (n < 0) {
            fprintf(stderr, "store: read %s: %s\n", path, strerror(errno));
            goto fail;
        }
        buf[n] = '\0';
        if (close(fd) != 0) {
            fd = -1;
            fprintf(stderr, "store: close %s: %s\n", path, strerror(errno));
            goto fail;
        }
        fd = -1;
        if (parse_boot_id(buf, &cur) != 0) {
            errno = EINVAL;
            fprintf(stderr, "store: %s does not hold a boot id counter\n", path);
            goto fail;
        }
    }

    n = snprintf(buf, sizeof(buf), "%" PRIu64 "\n", cur + 1);
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        fprintf(stderr, "store: open %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    made_tmp = 1;
    if (write_all(fd, buf, (size_t)n, &done) != 0) {
        fprintf(stderr, "store: write %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    if (fsync(fd) != 0) {
        fprintf(stderr, "store: fsync %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    if (close(fd) != 0) {
        fd = -1;
        fprintf(stderr, "store: close %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    fd = -1;
    if (rename(tmp, path) != 0) {
        fprintf(stderr, "store: rename %s: %s\n", tmp, strerror(errno));
        goto fail;
    }
    made_tmp = 0;
    if (fsync_dir(dir) != 0)
        goto fail;
    *out = cur + 1;
    return 0;

fail:
    e = errno;
    close_quiet(fd, tmp);
    if (made_tmp && unlink(tmp) != 0)
        fprintf(stderr, "store: unlink %s: %s\n", tmp, strerror(errno));
    errno = e;
    return -1;
}

/* Shared by seglog_open() and seglog_rotate(): creates
 * <dir>/seg-<boot_id>-<index>.cs370 (it must not exist yet), writes and
 * syncs the header, fsyncs dir, and attaches it. Does not touch
 * l->appended or any other counter: the caller decides what carries over. */
static int open_segment(struct seglog *l, const char *dir, uint64_t boot_id, uint32_t index,
                        uint64_t wall_s, char *name, size_t name_len)
{
    char seg[64], path[PATH_MAX];
    struct seglog_header h;
    size_t done;
    int fd = -1, e;

    snprintf(seg, sizeof(seg), "seg-%" PRIu64 "-%" PRIu32 ".cs370", boot_id, index);
    if (join(path, sizeof(path), dir, seg) != 0)
        return -1;
    if (name && name_len)
        snprintf(name, name_len, "%s", seg);

    fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) {
        e = errno;
        fprintf(stderr, "store: create %s: %s\n", path, strerror(e));
        /* Marks l stopped for any reason, not just ENOSPC: on rotation
         * (unlike seglog_open(), whose caller treats any failure as fatal
         * to startup regardless) a non-ENOSPC error would otherwise leave
         * l->state == SEGLOG_OK with no fd, so seglog_append() keeps
         * failing (correctly) but the heartbeat keeps reporting "ok". */
        stop(l, e, "create segment", 0);
        errno = e;
        return -1;
    }

    memset(&h, 0, sizeof(h));
    memcpy(h.magic, SEGLOG_MAGIC, sizeof(h.magic));
    h.boot_id = boot_id;
    h.boot_wall_s = wall_s;
    h.version = SEGLOG_VERSION;
    h.crc32 = crc32_of(&h, offsetof(struct seglog_header, crc32));

    if (write_all(fd, &h, sizeof(h), &done) != 0) {
        fprintf(stderr, "store: write header %s: %s\n", path, strerror(errno));
        goto fail;
    }
    if (fdatasync(fd) != 0) {
        fprintf(stderr, "store: fdatasync %s: %s\n", path, strerror(errno));
        goto fail;
    }
    if (fsync_dir(dir) != 0 || seglog_attach(l, fd) != 0)
        goto fail;
    l->boot_id = boot_id;
    l->index = index;
    return 0;

fail:
    /* A segment without a durable header is useless; remove it. */
    e = errno;
    close_quiet(fd, path);
    if (unlink(path) != 0)
        fprintf(stderr, "store: unlink %s: %s\n", path, strerror(errno));
    stop(l, e, "segment header", 0); /* any reason, not just ENOSPC; see above */
    errno = e;
    return -1;
}

int seglog_open(struct seglog *l, const char *dir, uint64_t boot_id, uint64_t wall_s,
                char *name, size_t name_len)
{
    seglog_init(l);
    return open_segment(l, dir, boot_id, 0, wall_s, name, name_len);
}

int seglog_should_rotate(const struct seglog *l, off_t max_bytes)
{
    return l->state == SEGLOG_OK && l->fd >= 0 && l->size >= max_bytes;
}

int seglog_rotate(struct seglog *l, const char *dir, uint64_t wall_s, char *name, size_t name_len)
{
    uint64_t boot_id = l->boot_id;
    uint32_t next_index = l->index + 1;

    /* Captured before the close: seglog_close() leaves boot_id, index and
     * appended alone (it only syncs and closes fd), but reading them from l
     * again afterward would rely on that staying true. */
    if (seglog_close(l) != 0)
        return -1;
    return open_segment(l, dir, boot_id, next_index, wall_s, name, name_len);
}

/* Finds the highest index of seg-<boot_id>-<n>.cs370 actually present in
 * dir: once rotation exists, only the *last* segment of a boot can have a
 * torn tail (earlier ones were cleanly closed, fully synced, before the
 * boot rotated away from them), so recovery must not assume index 0.
 * Returns 1 and sets *out if boot_id has at least one segment, 0 (not an
 * error) if it has none, -1 if dir could not be opened or scanned (logged;
 * a scan that fails partway through may have missed the true highest
 * index, so this is -1 even if it found one before the failure). */
static int highest_index(const char *dir, uint64_t boot_id, uint32_t *out)
{
    DIR *d = opendir(dir);
    struct dirent *ent;
    int rc = 0; /* 0 = none found yet, 1 = found, -1 = scan failed */

    if (!d) {
        fprintf(stderr, "store: recover opendir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    for (;;) {
        uint64_t id;
        uint32_t idx;
        int consumed = 0;

        errno = 0; /* readdir() returns NULL for both end-of-directory and error */
        ent = readdir(d);
        if (!ent) {
            if (errno != 0) {
                fprintf(stderr, "store: recover readdir %s: %s\n", dir, strerror(errno));
                rc = -1;
            }
            break;
        }
        if (sscanf(ent->d_name, "seg-%" SCNu64 "-%" SCNu32 ".cs370%n", &id, &idx, &consumed) != 2)
            continue;
        if (consumed != (int)strlen(ent->d_name) || id != boot_id)
            continue;
        if (rc != 1 || idx > *out)
            *out = idx;
        rc = 1;
    }
    if (closedir(d) != 0)
        fprintf(stderr, "store: recover closedir %s: %s\n", dir, strerror(errno));
    return rc;
}

int seglog_recover(const char *dir, uint64_t prev_boot_id)
{
    char seg[64], path[PATH_MAX];
    struct seglog_header h;
    struct cs370_record r;
    struct stat st;
    off_t good, pos;
    ssize_t n;
    uint64_t id;
    uint32_t idx = 0;
    int fd = -1, e, found;

    /* Walk backward from prev_boot_id for the nearest segment that actually
     * exists: a boot can bump the boot_id counter and then die (ENOSPC,
     * killed, any other early exit) before ever creating a segment, which
     * would otherwise leave the real previous segment, further back,
     * permanently unrepaired. id == 0 means no earlier boot ever created
     * one either. */
    for (id = prev_boot_id; id > 0; id--) {
        found = highest_index(dir, id, &idx);
        if (found < 0)
            return -1;
        if (!found)
            continue;

        snprintf(seg, sizeof(seg), "seg-%" PRIu64 "-%" PRIu32 ".cs370", id, idx);
        if (join(path, sizeof(path), dir, seg) != 0)
            return -1;

        fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd >= 0)
            break;
        if (errno != ENOENT) {
            fprintf(stderr, "store: recover open %s: %s\n", path, strerror(errno));
            return -1;
        }
        /* Vanished between the scan and the open (never expected within a
         * single-threaded startup, but handled rather than failing hard):
         * keep searching further back. */
    }
    if (id == 0)
        return 0; /* no previous segment exists at all */

    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "store: recover fstat %s: %s\n", path, strerror(errno));
        goto fail;
    }
    if (st.st_size < (off_t)sizeof(h)) {
        fprintf(stderr, "store: recover %s: shorter than its header, leaving as found\n", path);
        close_quiet(fd, path);
        return 0;
    }

    n = pread(fd, &h, sizeof(h), 0);
    if (n < 0) {
        fprintf(stderr, "store: recover read header %s: %s\n", path, strerror(errno));
        goto fail;
    }
    if ((size_t)n != sizeof(h) || memcmp(h.magic, SEGLOG_MAGIC, sizeof(h.magic)) != 0 ||
        h.version != SEGLOG_VERSION ||
        h.crc32 != crc32_of(&h, offsetof(struct seglog_header, crc32))) {
        fprintf(stderr, "store: recover %s: bad header, leaving as found\n", path);
        close_quiet(fd, path);
        return 0;
    }

    good = (off_t)sizeof(h);
    pos = good;
    while (pos + (off_t)sizeof(r) <= st.st_size) {
        n = pread(fd, &r, sizeof(r), pos);
        if (n < 0) {
            fprintf(stderr, "store: recover read %s at %jd: %s\n", path, (intmax_t)pos,
                    strerror(errno));
            goto fail;
        }
        if ((size_t)n != sizeof(r) || r.crc32 != crc32_of(&r, offsetof(struct cs370_record, crc32)))
            break;
        pos += (off_t)sizeof(r);
        good = pos;
    }

    if (good < st.st_size) {
        if (ftruncate(fd, good) != 0) {
            fprintf(stderr, "store: recover ftruncate %s to %jd: %s\n", path, (intmax_t)good,
                    strerror(errno));
            goto fail;
        }
        if (fdatasync(fd) != 0) {
            fprintf(stderr, "store: recover fdatasync %s: %s\n", path, strerror(errno));
            goto fail;
        }
        fprintf(stderr, "store recover truncated %jd\n", (intmax_t)(st.st_size - good));
    }
    if (close(fd) != 0) {
        fprintf(stderr, "store: recover close %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;

fail:
    e = errno;
    close_quiet(fd, path);
    errno = e;
    return -1;
}

int seglog_attach(struct seglog *l, int fd)
{
    struct stat st;

    if (fstat(fd, &st) != 0) {
        fprintf(stderr, "store: fstat segment: %s\n", strerror(errno));
        return -1;
    }
    l->fd = fd;
    l->size = st.st_size;
    return 0;
}

int seglog_append(struct seglog *l, const struct cs370_record *r, uint64_t now)
{
    size_t done;

    if (l->state != SEGLOG_OK || l->fd < 0) {
        errno = l->err ? l->err : EBADF;
        return -1;
    }
    if (write_all(l->fd, r, sizeof(*r), &done) != 0) {
        int e = errno;
        /* Cut a partial record back off so the file stays whole records. */
        if (done > 0 && ftruncate(l->fd, l->size) != 0)
            fprintf(stderr, "store: ftruncate after short write: %s, torn record left at %jd\n",
                    strerror(errno), (intmax_t)l->size);
        stop(l, e, "write", 1);
        return -1;
    }
    l->size += (off_t)sizeof(*r);
    l->appended++;
    if (l->unsynced++ == 0)
        l->first_unsynced_ns = now;
    if (l->unsynced >= SEGLOG_SYNC_EVERY)
        return seglog_sync(l);
    return 0;
}

int seglog_sync_due(const struct seglog *l, uint64_t now)
{
    return now >= seglog_sync_deadline(l);
}

uint64_t seglog_sync_deadline(const struct seglog *l)
{
    if (l->state != SEGLOG_OK || l->fd < 0 || l->unsynced == 0)
        return UINT64_MAX;
    return l->first_unsynced_ns + SEGLOG_SYNC_NS;
}

int seglog_sync(struct seglog *l)
{
    if (l->state != SEGLOG_OK || l->fd < 0 || l->unsynced == 0)
        return 0;
    if (fdatasync(l->fd) != 0) {
        int e = errno;
        fprintf(stderr, "store: fdatasync: %s, unsynced=%u may be lost\n", strerror(e),
                l->unsynced);
        stop(l, e, "fdatasync", 0);
        return -1;
    }
    l->unsynced = 0;
    return 0;
}

int seglog_close(struct seglog *l)
{
    int rc = seglog_sync(l);

    if (l->fd >= 0 && close(l->fd) != 0) {
        int e = errno;
        fprintf(stderr, "store: close segment: %s\n", strerror(e));
        /* Marks l stopped here, not just logged, so a close failure during
         * seglog_rotate() (the fd a rotation closes on its way to the next
         * segment) can't leave state == SEGLOG_OK with fd == -1: the same
         * bug class open_segment() now guards against on its own
         * failures. Harmless at the final shutdown close in main.c, which
         * already turns this return value into a bad exit status and never
         * reads l again. */
        stop(l, e, "close segment", 0);
        rc = -1;
    }
    l->fd = -1;
    return rc;
}

int seglog_retain(const char *dir, uint64_t now_wall_s, uint64_t max_age_s,
                  const char *keep_name)
{
    DIR *d = opendir(dir);
    struct dirent *ent;
    int rc = 0;

    if (!d) {
        fprintf(stderr, "store: retain opendir %s: %s\n", dir, strerror(errno));
        return -1;
    }
    for (;;) {
        char path[PATH_MAX];
        struct stat st;
        uint64_t id, age;
        uint32_t idx;
        int consumed = 0;

        errno = 0; /* readdir() returns NULL for both end-of-directory and error */
        ent = readdir(d);
        if (!ent) {
            if (errno != 0) {
                fprintf(stderr, "store: retain readdir %s: %s\n", dir, strerror(errno));
                rc = -1;
            }
            break;
        }
        if (sscanf(ent->d_name, "seg-%" SCNu64 "-%" SCNu32 ".cs370%n", &id, &idx, &consumed) != 2 ||
            consumed != (int)strlen(ent->d_name))
            continue; /* not a segment file: boot_id, boot_id.tmp, ... */
        if (keep_name && strcmp(ent->d_name, keep_name) == 0)
            continue; /* never delete the segment currently being written to */

        if (join(path, sizeof(path), dir, ent->d_name) != 0) {
            rc = -1;
            continue;
        }
        if (stat(path, &st) != 0) {
            fprintf(stderr, "store: retain stat %s: %s\n", path, strerror(errno));
            rc = -1;
            continue;
        }
        /* A negative st_mtime (before 1970) casts to a huge uint64_t, so
         * the comparison below is false and age comes out 0 -- treated as
         * not-yet-old, not wrapped into a bogus huge age. */
        age = (uint64_t)st.st_mtime < now_wall_s ? now_wall_s - (uint64_t)st.st_mtime : 0;
        if (age < max_age_s)
            continue;

        if (unlink(path) != 0) {
            fprintf(stderr, "store: retain unlink %s: %s\n", path, strerror(errno));
            rc = -1;
            continue;
        }
        fprintf(stderr, "store retention deleted %s\n", ent->d_name);
    }
    if (closedir(d) != 0) {
        fprintf(stderr, "store: retain closedir %s: %s\n", dir, strerror(errno));
        rc = -1;
    }
    return rc;
}
