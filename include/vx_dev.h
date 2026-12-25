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

#endif /* VX_DEV_H */
