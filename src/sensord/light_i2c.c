#include "light_i2c.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <linux/i2c-dev.h>
#include <linux/i2c.h>

/* TSL2591 register map (docs/DESIGN.md section 5): command bytes already
 * include the chip's COMMAND_BIT|TRANSACTION_NORMAL framing, so these are
 * used as-is, not OR'd with anything further. */
#define REG_ENABLE  0xA0
#define REG_CONTROL 0xA1
#define REG_ID      0xB2
#define REG_STATUS  0xB3
#define REG_C0DATA  0xB4 /* C0DATAL; C0DATAH/C1DATAL/C1DATAH follow */

#define TSL2591_ID        0x50
#define ENABLE_PON_AEN    0x03 /* power on + ALS enable */
#define CONTROL_MED_100MS 0x10 /* gain 25x, integration 100 ms */
#define STATUS_AVALID     0x01 /* a completed ALS conversion is available */

#define LIGHT_ATIME_MS 100.0f
#define LIGHT_GAIN     25.0f
#define LIGHT_CPL      (LIGHT_ATIME_MS * LIGHT_GAIN / 408.0f)

/* The 100 ms integration time's ADC max count (65535 at longer times,
 * not used here since integration time is fixed at startup). */
#define LIGHT_SATURATED_COUNT 36863u

static int smbus_access(int fd, __u8 read_write, __u8 command, int size, union i2c_smbus_data *data)
{
    struct i2c_smbus_ioctl_data args = {
        .read_write = read_write,
        .command = command,
        .size = size,
        .data = data,
    };

    return ioctl(fd, I2C_SMBUS, &args);
}

static int smbus_read_byte_data(int fd, uint8_t command, uint8_t *out)
{
    union i2c_smbus_data data;

    if (smbus_access(fd, I2C_SMBUS_READ, command, I2C_SMBUS_BYTE_DATA, &data) != 0)
        return -1;
    *out = data.byte;
    return 0;
}

static int smbus_write_byte_data(int fd, uint8_t command, uint8_t value)
{
    union i2c_smbus_data data;

    data.byte = value;
    return smbus_access(fd, I2C_SMBUS_WRITE, command, I2C_SMBUS_BYTE_DATA, &data);
}

/* I2C_SMBUS_I2C_BLOCK_DATA: a plain N-byte read after the command byte,
 * no SMBus length byte on the wire (docs/DESIGN.md section 5: word reads
 * on this bus return only one byte, but this block mode reads all 4
 * channel bytes correctly, confirmed on the Pi). The caller sets
 * data.block[0] to the requested length; the driver does the same with
 * the actual length read, and the bytes themselves start at block[1]. */
static int smbus_read_i2c_block(int fd, uint8_t command, uint8_t *buf, size_t len)
{
    union i2c_smbus_data data;

    if (len == 0 || len > I2C_SMBUS_BLOCK_MAX) {
        errno = EINVAL;
        return -1;
    }
    data.block[0] = (uint8_t)len;
    if (smbus_access(fd, I2C_SMBUS_READ, command, I2C_SMBUS_I2C_BLOCK_DATA, &data) != 0)
        return -1;
    memcpy(buf, &data.block[1], len);
    return 0;
}

int light_i2c_init(const char *bus_path)
{
    int fd = open(bus_path, O_RDWR | O_CLOEXEC);
    uint8_t id;

    if (fd < 0)
        return -1;
    if (ioctl(fd, I2C_SLAVE, LIGHT_I2C_ADDR) != 0)
        goto fail;
    if (smbus_read_byte_data(fd, REG_ID, &id) != 0)
        goto fail;
    if (id != TSL2591_ID) {
        errno = ENODEV; /* answered, but not a TSL2591 */
        goto fail;
    }
    if (smbus_write_byte_data(fd, REG_ENABLE, ENABLE_PON_AEN) != 0)
        goto fail;
    if (smbus_write_byte_data(fd, REG_CONTROL, CONTROL_MED_100MS) != 0)
        goto fail;
    return fd;

fail: {
    int e = errno; /* close() may change errno even on success (POSIX) */

    close(fd);
    errno = e;
    return -1;
}
}

void light_i2c_close(int fd)
{
    if (fd >= 0)
        close(fd);
}

int light_i2c_read_channels(int fd, uint16_t *c0, uint16_t *c1)
{
    uint8_t buf[4], status;

    /* AVALID: a completed conversion is available. Clear right after
     * ENABLE (or a reinit) while the first ~100 ms integration is still
     * in progress; reading the channels then would return C0=C1=0, a
     * valid-looking 0 lux rather than "no data yet". Checked on every
     * read, not just the first, since the same gap follows any reinit
     * after an I2C error. */
    if (smbus_read_byte_data(fd, REG_STATUS, &status) != 0)
        return -1;
    if (!(status & STATUS_AVALID)) {
        errno = EAGAIN;
        return -1;
    }
    if (smbus_read_i2c_block(fd, REG_C0DATA, buf, sizeof(buf)) != 0)
        return -1;
    *c0 = (uint16_t)buf[0] | ((uint16_t)buf[1] << 8);
    *c1 = (uint16_t)buf[2] | ((uint16_t)buf[3] << 8);
    return 0;
}

float light_lux(uint16_t c0, uint16_t c1, int *saturated)
{
    float raw;

    *saturated = (c0 >= LIGHT_SATURATED_COUNT || c1 >= LIGHT_SATURATED_COUNT) ? 1 : 0;
    if (c0 == 0)
        return 0.0f; /* darkness, and avoids dividing by zero below */
    raw = ((float)c0 - (float)c1) * (1.0f - (float)c1 / (float)c0);
    if (raw < 0.0f) /* algebraically (C0-C1)^2/C0 cannot be negative; guards float rounding only */
        raw = 0.0f;
    return raw / LIGHT_CPL;
}

enum light_outcome light_decide(int read_rc, int read_errno, uint16_t c0, uint16_t c1, float *lux,
                                 int *saturated)
{
    if (read_rc == 0) {
        *lux = light_lux(c0, c1, saturated);
        return LIGHT_OK;
    }
    *lux = 0.0f;
    *saturated = 0;
    return (read_errno == EAGAIN) ? LIGHT_NOT_READY : LIGHT_ERROR;
}
