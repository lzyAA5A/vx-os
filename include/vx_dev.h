/* vx_dev.h - portable drivers for the two things hanging off the board:
 * an SSD1306 128x64 OLED on I2C and a DHT22 temperature/humidity sensor on a
 * single GPIO pin.  Both sit on top of the port_* primitives, so the exact
 * same driver code runs in the PC simulator (which fakes the devices) and on
 * the RA4M1 (which bit-bangs them). */
#ifndef VX_DEV_H
#define VX_DEV_H

#include "vx.h"

/* ============================== OLED (SSD1306) ============================= */
/* 128 x 64 pixels = 8 text rows of 8 pixels, 21 characters per row in the 5x7
 * font with one column of spacing.  The driver keeps a 168-byte text grid and
 * rebuilds only the page (row) that changed, so a one-line update costs one
 * 128-byte I2C transfer instead of a full 1 KB refresh. */

#define OLED_ROWS      8
#define OLED_COLS      21
#define OLED_ADDR_A    0x3C          /* the usual module strap */
#define OLED_ADDR_B    0x3D          /* the other one */

int  oled_init(void);                /* 0 = found and initialised, <0 = no display */
int  oled_present(void);             /* 1 once oled_init() found the display */
int  oled_addr(void);                /* 7-bit address, 0 when absent */
void oled_clear(void);               /* blank the screen and the text grid */
int  oled_text(int row, const char *s);  /* write one row (0..7), flushed at once */
int  oled_flush(void);               /* push all 8 rows (after many writes) */
void oled_row_text(int row, char *out, int outlen); /* read back the grid (tests) */

/* ================================= DHT22 ================================== */
/* Temperature and humidity in tenths (175 = 17.5 C).  dht_read() always talks
 * to the wire; dht_temp()/dht_hum() reuse the last reading for 2 s, because the
 * sensor itself refuses to be sampled faster than that - and because a C
 * program naturally calls them one after the other and must get a matching
 * pair of numbers. */
int  dht_read(int pin, int *temp10, int *hum10);  /* 0 ok, <0 error */
int  dht_temp(int pin);              /* tenths of C, -9999 when there is no reading */
int  dht_hum(int pin);               /* tenths of %, -1 when there is no reading */

/* ============================ RTC (SD2405AL) ============================== */
/* The DFRobot Gravity SD2405 RTC sits on I2C at 0x32.  Registers 0x00..0x06
 * are sec/min/hour/week/day/month/year in BCD; the hour register has bit7 =
 * "24 hour mode" and bit5 = PM in 12 hour mode; writing needs the three
 * WRTC enable bits set first (CTR2 bit7, then CTR1 bit7+bit2) or the chip
 * silently ignores the bytes.  A fresh chip runs at 10:00:00 with year=0xFF
 * and day=0x00 - i.e. the oscillator ticks but the calendar was never set,
 * which is exactly what rtc_valid() reports. */

#define RTC_ADDR      0x32           /* 7-bit address */

struct vx_clock {
    u8 year;                         /* 0..99  -> 2000 + year */
    u8 month;                        /* 1..12 */
    u8 day;                          /* 1..31 */
    u8 hour;                         /* 0..23 */
    u8 minute;                       /* 0..59 */
    u8 second;                       /* 0..59 */
    u8 week;                         /* 0..6, 0 = Sunday */
};

int  rtc_present(void);              /* 1 = something ACKs at 0x32 */
int  rtc_read(struct vx_clock *c);   /* 0 ok, -1 no answer, -2 bad BCD */
int  rtc_write(const struct vx_clock *c);  /* 0 ok, <0 error */
int  rtc_valid(const struct vx_clock *c);  /* 1 = plausible calendar */
int  rtc_day_of_week(int y, int m, int d); /* 0..6, 0 = Sunday */
void rtc_format(const struct vx_clock *c, char *out, int outlen); /* 19 chars */

#endif /* VX_DEV_H */
