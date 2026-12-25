/* dht.c - DHT22 (AM2302) temperature and humidity, checksum and scaling.
 *
 * The bit-banging lives in the port (port_dht_raw) because it needs
 * microsecond timing; everything that can be wrong with the answer is checked
 * here: the 8-bit checksum, and the sign bit of the temperature word (the
 * DHT22 sends negative temperatures as a magnitude with bit 15 set).
 *
 * Values are handed out in tenths of a degree / tenths of a percent, so the
 * shell and the VM never have to touch floating point (the VM has none).
 */
#include "vx.h"
#include "vx_dev.h"

#define DHT_MIN_GAP_MS 2100u      /* the sensor is not to be polled faster */

static u8  g_have;
static int g_pin = -1;
static u32 g_when;
static int g_temp10;
static int g_hum10;

int dht_read(int pin, int *temp10, int *hum10)
{
    u8 d[5];
    u32 sum;
    int t, h, rc;

    rc = port_dht_raw(pin, d);
    if (rc != 0) return rc < 0 ? rc : -1;          /* -1 timeout, -2 no 40 bits */

    sum = (u32)d[0] + d[1] + d[2] + d[3];
    if ((sum & 0xFFu) != (u32)d[4]) return -10;     /* checksum mismatch */

    h = ((int)d[0] << 8) | d[1];
    t = (((int)d[2] & 0x7F) << 8) | d[3];
    if (d[2] & 0x80) t = -t;                       /* negative temperature */
    if (h > 1000 || t < -400 || t > 800) return -11;   /* implausible value */

    g_have = 1;
    g_pin = pin;
    g_when = port_time_ms();
    g_temp10 = t;
    g_hum10 = h;
    if (temp10) *temp10 = t;
    if (hum10) *hum10 = h;
    return 0;
}

/* one reading shared by dht_temp()/dht_hum() so a program asking for both gets
 * the same sample, and so we never poll the sensor faster than it allows */
static int dht_sample(int pin)
{
    if (g_have && g_pin == pin && (port_time_ms() - g_when) < DHT_MIN_GAP_MS)
        return 0;
    if (dht_read(pin, 0, 0) != 0) {
        g_have = 0;
        return -1;
    }
    return 0;
}

int dht_temp(int pin)
{
    if (dht_sample(pin) != 0) return -9999;
    return g_temp10;
}

int dht_hum(int pin)
{
    if (dht_sample(pin) != 0) return -1;
    return g_hum10;
}
