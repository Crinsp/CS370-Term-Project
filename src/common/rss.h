/* Current resident set size, for a daemon's own heartbeat line (the 48-hour
 * soak needs memory in every heartbeat, not just event counts, to catch a
 * slow leak). */
#ifndef CS370_RSS_H
#define CS370_RSS_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Kilobytes resident right now, from /proc/self/statm, or -1 on failure
 * (logged; CLAUDE.md wants every syscall's error path handled).
 *
 * Not getrusage()'s ru_maxrss: Linux carries the peak across execve(), so a
 * daemon started by systemd reported systemd's own peak (12324 kB for every
 * C daemon on the Pi, against about 1400 kB actually resident) and the
 * number could never move, which hid exactly the leak it exists to show.
 * Current RSS climbs with a leak and also shows memory being given back.
 * Linux-only, like the rest of the systems core. No allocation. */
static inline long cs370_rss_kb(void)
{
    char buf[128];
    ssize_t n = -1;
    long pages = -1, size_pages, page_kb;
    int fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);

    if (fd < 0) {
        fprintf(stderr, "rss: open /proc/self/statm: %s\n", strerror(errno));
        return -1;
    }
    do {
        n = read(fd, buf, sizeof(buf) - 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        fprintf(stderr, "rss: read /proc/self/statm: %s\n", strerror(errno));
    if (close(fd) != 0)
        fprintf(stderr, "rss: close /proc/self/statm: %s\n", strerror(errno));
    if (n <= 0)
        return -1;
    buf[n] = '\0';
    /* "size resident shared text lib data dt", in pages. */
    if (sscanf(buf, "%ld %ld", &size_pages, &pages) != 2 || pages < 0) {
        fprintf(stderr, "rss: /proc/self/statm: unexpected contents\n");
        return -1;
    }
    page_kb = sysconf(_SC_PAGESIZE) / 1024;
    if (page_kb <= 0) {
        fprintf(stderr, "rss: sysconf(_SC_PAGESIZE) failed\n");
        return -1;
    }
    return pages * page_kb;
}

#endif
