/* Peak resident set size, for a daemon's own heartbeat line (the 48-hour
 * soak needs memory in every heartbeat, not just event counts, to catch a
 * slow leak). */
#ifndef CS370_RSS_H
#define CS370_RSS_H

#include <sys/resource.h>

/* Kilobytes, or -1 on failure. Peak (ru_maxrss), not current RSS: a leak
 * shows up as this climbing monotonically over a long run, which is
 * exactly what a periodic heartbeat needs to catch. On Linux ru_maxrss is
 * already in KB (POSIX leaves the unit unspecified; this project targets
 * the Pi's Linux only). */
static inline long cs370_rss_kb(void)
{
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0)
        return -1;
    return ru.ru_maxrss;
}

#endif
