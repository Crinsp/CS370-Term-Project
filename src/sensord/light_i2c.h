#ifndef CS370_LIGHT_I2C_H
#define CS370_LIGHT_I2C_H

#include <stdint.h>

/*
 * Reads the TSL2591 over raw I2C (docs/DESIGN.md section 5: device 0x29
 * on /dev/i2c-1, ID register 0xB2 == 0x50, ENABLE 0xA0, CONTROL 0xA1,
 * channel data 0xB4-0xB7 read as one 4-byte I2C block -- not two word
 * reads, which this bus truncates to one byte each, confirmed on the Pi).
 *
 * Register access goes through the kernel's I2C_SMBUS ioctl directly
 * (linux/i2c-dev.h, linux/i2c.h): our own register code, no libi2c
 * linked. light_lux() is pure math with no I/O, so it is unit-testable
 * on known channel counts without any hardware or a fake bus.
 */

#define LIGHT_I2C_DEFAULT_BUS "/dev/i2c-1"
#define LIGHT_I2C_ADDR 0x29

/* Opens bus_path, selects address 0x29, checks the ID register reads
 * 0x50 (the TSL2591 part ID -- anything else means this is not a
 * TSL2591, or nothing answered), then fixes gain and integration time
 * (ENABLE = PON|AEN, CONTROL = medium gain/100 ms) so lux stays
 * comparable across samples. Returns an open fd, or -1 with errno set
 * (the fd is closed again before returning on any failed step). */
int light_i2c_init(const char *bus_path);

void light_i2c_close(int fd);

/* Checks the status register's AVALID bit, then reads C0 (visible + IR)
 * and C1 (IR) as one 4-byte block starting at 0xB4. Returns 0, or -1
 * with errno set: EAGAIN if AVALID is clear (the first conversion after
 * ENABLE, or after any reinit, takes about 100 ms; without this check a
 * read taken too soon would return C0=C1=0, a valid-looking 0 lux rather
 * than "no data yet"), otherwise from the ioctl calls underneath, same
 * as a real I2C NACK or bus error would report. */
int light_i2c_read_channels(int fd, uint16_t *c0, uint16_t *c1);

/* Converts one C0/C1 reading into lux, for light_i2c_init()'s fixed
 * gain (25x) and integration time (100 ms): CPL = ATIME_ms * G / 408.0,
 * lux = max((C0 - C1) * (1 - C1/C0), 0) / CPL (docs/DESIGN.md section
 * 5). C0 == 0 (no light at all) returns 0 rather than dividing by it.
 * *saturated is set to 1 if either channel hit the 100 ms ADC's max
 * count (36863), 0 otherwise -- the caller flags that reading SUSPECT. */
float light_lux(uint16_t c0, uint16_t c1, int *saturated);

/* What a caller should do with one light_i2c_read_channels() call's
 * result -- pure classification of (rc, errno), no I/O, so the
 * EAGAIN-versus-genuine-error distinction is unit-testable without any
 * I2C hardware (tests/c/test_light_i2c.c). A past bug treated EAGAIN
 * (LIGHT_NOT_READY here) the same as a real error: reiniting on it
 * restarted the same conversion right before the next immediate read,
 * which hit EAGAIN again, forever. */
enum light_outcome {
    LIGHT_OK,        /* read_rc == 0: *lux and *saturated are filled */
    LIGHT_NOT_READY, /* AVALID was clear; not an error, don't reinit */
    LIGHT_ERROR,     /* a genuine I2C failure; the caller should reinit */
};

enum light_outcome light_decide(int read_rc, int read_errno, uint16_t c0, uint16_t c1, float *lux,
                                 int *saturated);

#endif
