#ifndef CS370_DHT_IIO_H
#define CS370_DHT_IIO_H

#include <stddef.h>
#include <stdint.h>

/*
 * Reads the DHT11 through the kernel's dht11 IIO driver via sysfs
 * (docs/DESIGN.md section 5: dtoverlay=dht11,gpiopin=4, confirmed on the
 * Pi: /sys/bus/iio/devices/iio:device0 named "dht11@4", in_temp_input and
 * in_humidityrelative_input in milli-units).
 *
 * Pure sysfs I/O: no record.h or protocol knowledge, and nothing here is
 * logged, so a caller can retry or build a MISSING record without a log
 * line per internal step. base_dir is a parameter rather than a hardcoded
 * path so tests can point it at a fake tree instead of real hardware.
 */

#define DHT_IIO_DEFAULT_BASE "/sys/bus/iio/devices"

/* Searches base_dir for an IIO device whose "name" file starts with
 * "dht11" (the name carries the GPIO number, e.g. "dht11@4", so the match
 * is a prefix, not an exact string). On a match, writes that device's own
 * directory ("<base_dir>/<entry>") into dir. Returns 0, or -1 with errno
 * set: ENOENT if no device matched, ENAMETOOLONG if the path would not
 * fit dir, or whatever opendir()/readdir() set if base_dir itself could
 * not be read or a mid-scan error interrupted the search. The caller
 * decides what any of these means (sensord treats a missing device as
 * MISSING samples and retries the search with backoff, issue #81;
 * nothing here is logged).
 *
 * Called until it first succeeds: the caller then keeps reading the
 * directory this returns for as long as it runs. If the device were ever renumbered
 * (e.g. unplugged and replugged under a new iio:deviceN), reads against
 * the stale path would simply start failing -- becoming MISSING records,
 * same as any other read failure -- rather than sensord noticing and
 * re-running this search. Acceptable for an advisory sensor: the
 * dashboard shows the gap either way, and the supervisor's restart picks
 * up the new path. */
int dht_iio_find(char *dir, size_t len, const char *base_dir);

/* Reads one sample from the device directory dir, as dht_iio_find() wrote
 * it: in_temp_input and in_humidityrelative_input, both milli-units,
 * divided by 100 into record.h's x10 units (e.g. 17800 millidegC becomes
 * 178, i.e. 17.8 degC x10). Returns 0 and fills temp_c_x10 and rh_x10 on
 * success, -1 on any failure, with errno always left meaningful (not
 * merely nonzero by accident): ENOENT/EACCES/etc. from a missing or
 * unreadable file, EIO from a short read, EINVAL for content that is not
 * a clean integer, or ERANGE for a value that would not fit the record's
 * fields. The caller treats a failure as one missed read, not fatal. */
int dht_iio_read(const char *dir, int16_t *temp_c_x10, uint16_t *rh_x10);

#endif
