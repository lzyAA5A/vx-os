/* rtc.c - SD2405AL real-time clock driver (DFRobot Gravity RTC, I2C 0x32).
 *
 * Register map (datasheet; the Linux driver drivers/rtc/rtc-sd2405al.c uses
 * exactly the same layout):
 *
 *   0x00 sec   0x01 min   0x02 hour   0x03 week   0x04 day
 *   0x05 month 0x06 year            all BCD
 *   0x0F CTR1  bit7 WRTC3, bit2 WRTC2      (write enables, set second)
 *   0x10 CTR2  bit7 WRTC1                  (write enables, set first)
 *   0x11 CTR3  0x12 TTF  0x13 CNTDWN
 *   0x14..0x1F general purpose RAM (not a clock, reads back as garbage)
 *
 * The chip powers up at 10:00:00 with year = 0xFF and day = 0x00: the
 * oscillator runs (seconds advance) but the calendar was never set, so
 * rtc_valid() is what tells "clock answer" from "date makes sense".
 *
 * Reading is one transaction: write the register pointer 0x00, then read
 * seven bytes.  Writing is picky - the whole calendar is ignored unless
 * WRTC1 is set first and WRTC2|WRTC3 after it, so rtc_reg_modify() does the
 * read-modify-write the Linux driver does with regmap_update_bits().
 *
 * MEASURED ON THE CHIP (tools probe, 2026-12-27): this part only honours the
 * register pointer for WRITES.  A read always starts at register 0x00 no
 * matter what pointer was written - "read register 0x0F, one byte" returns
 * the SECONDS register, and "read 0x0F, four bytes" returns sec/min/hour/week.
 * A naive read-modify-write of CTR1 therefore ORs the seconds value into the
 * control register: the clock started running about twice as fast and the
 * next rtc_write() was refused outright.  So every control-register read here
 * is a burst from 0x00 and the byte is picked out of it. */
#include "vx.h"
#include "vx_dev.h"

#define RTC_BUS     0                  /* A4/A5, the same bus as the OLED */
#define REG_SEC     0x00
#define REG_CTR1    0x0F
#define REG_CTR2    0x10
#define REG_TTF     0x12

#define BIT_WRTC2   0x04
#define BIT_WRTC3   0x80
#define BIT_WRTC1   0x80
#define BIT_24H     0x80
#define BIT_PM      0x20

/* ---------------------------------------------------------------- helpers */
static int rtc_regs(int reg, u8 *buf, int len)
{
    u8 r = (u8)reg;
    if (port_i2c_write(RTC_BUS, RTC_ADDR, &r, 1) != 0) return -1;
    if (port_i2c_read(RTC_BUS, RTC_ADDR, buf, (u32)len) != 0) return -1;
    return 0;
}

static int rtc_reg_put(int reg, u8 val)
{
    u8 b[2];
    b[0] = (u8)reg;
    b[1] = val;
    return (port_i2c_write(RTC_BUS, RTC_ADDR, b, 2) == 0) ? 0 : -1;
}

/* read-modify-write, the same shape as regmap_update_bits() - but the read has
 * to be a burst from 0x00 because this chip ignores the pointer when reading
 * (measured, see the note at the top of the file) */
static int rtc_reg_modify(int reg, u8 mask, u8 val)
{
    u8 buf[0x11];
    int n = reg + 1;
    if (reg < 0 || n > (int)sizeof(buf)) return -1;
    if (rtc_regs(REG_SEC, buf, n) != 0) return -1;
    buf[reg] = (u8)((buf[reg] & (u8)~mask) | (val & mask));
    return rtc_reg_put(reg, buf[reg]);
}

static int bcd_dec(u8 v, u8 mask)
{
    int hi, lo;
    v = (u8)(v & mask);
    hi = (v >> 4) & 0x0F;
    lo = v & 0x0F;
    if (hi > 9 || lo > 9) return 100;          /* not BCD: rejects the field */
    return hi * 10 + lo;
}

static u8 bcd_enc(int v)
{
    if (v < 0) v = 0;
    if (v > 99) v = 99;
    return (u8)(((v / 10) << 4) | (v % 10));
}

/* -------------------------------------------------------------------- API */
int rtc_present(void)
{
    return (port_i2c_probe(RTC_BUS, RTC_ADDR) == 0) ? 1 : 0;
}

int rtc_read(struct vx_clock *c)
{
    u8 d[7];
    int hour;
    if (!c) return -1;
    if (rtc_regs(REG_SEC, d, 7) != 0) return -1;

    c->second = (u8)bcd_dec(d[0], 0x7F);
    c->minute = (u8)bcd_dec(d[1], 0x7F);
    if (d[2] & BIT_24H) {                      /* 24 hour mode */
        hour = bcd_dec(d[2], 0x3F);
    } else {                                   /* 12 hour mode, bit5 = PM */
        hour = bcd_dec(d[2], 0x1F);
        if (hour < 100 && (d[2] & BIT_PM)) hour += 12;
    }
    c->hour  = (u8)hour;
    c->week  = (u8)bcd_dec(d[3], 0x07);
    c->day   = (u8)bcd_dec(d[4], 0x3F);
    c->month = (u8)bcd_dec(d[5], 0x1F);
    c->year  = (u8)bcd_dec(d[6], 0xFF);
    return 0;
}

int rtc_valid(const struct vx_clock *c)
{
    if (!c) return 0;
    if (c->year > 99) return 0;                /* 0xFF after a power-on */
    if (c->month < 1 || c->month > 12) return 0;
    if (c->day < 1 || c->day > 31) return 0;
    if (c->hour > 23 || c->minute > 59 || c->second > 59) return 0;
    return 1;
}

/* Sakamoto's algorithm; 0 = Sunday, the same numbering the chip uses */
int rtc_day_of_week(int y, int m, int d)
{
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) y -= 1;
    return (y + y / 4 - y / 100 + y / 400 + t[(m - 1) % 12] + d) % 7;
}

int rtc_write(const struct vx_clock *c)
{
    u8 buf[8];
    int i;
    if (!c) return -1;
    if (!rtc_present()) return -1;

    buf[0] = REG_SEC;                          /* register pointer */
    buf[1] = bcd_enc(c->second);
    buf[2] = bcd_enc(c->minute);
    buf[3] = (u8)(bcd_enc(c->hour) | BIT_24H); /* always store in 24 hour mode */
    buf[4] = bcd_enc(rtc_day_of_week(2000 + c->year, c->month, c->day));
    buf[5] = bcd_enc(c->day);
    buf[6] = bcd_enc(c->month);
    buf[7] = bcd_enc(c->year);

    if (rtc_reg_modify(REG_CTR2, BIT_WRTC1, BIT_WRTC1) != 0) return -1;
    if (rtc_reg_modify(REG_CTR1, (u8)(BIT_WRTC3 | BIT_WRTC2),
                       (u8)(BIT_WRTC3 | BIT_WRTC2)) != 0) return -1;
    if (port_i2c_write(RTC_BUS, RTC_ADDR, buf, 8) != 0) return -1;
    rtc_reg_put(REG_TTF, 0x00);                /* clear the time-tick flag */
    rtc_reg_modify(REG_CTR1, (u8)(BIT_WRTC3 | BIT_WRTC2), 0);
    rtc_reg_modify(REG_CTR2, BIT_WRTC1, 0);
    (void)i;
    return 0;
}

/* "2026-12-27 00:20:00" - 19 characters, always NUL terminated */
void rtc_format(const struct vx_clock *c, char *out, int outlen)
{
    int i = 0;
    int y = (c->year <= 99) ? 2000 + c->year : 0;
    if (!out || outlen < 20) { if (out && outlen > 0) out[0] = 0; return; }
    out[i++] = (char)('0' + (y / 1000) % 10);
    out[i++] = (char)('0' + (y / 100) % 10);
    out[i++] = (char)('0' + (y / 10) % 10);
    out[i++] = (char)('0' + y % 10);
    out[i++] = '-';
    out[i++] = (char)('0' + (c->month / 10) % 10);
    out[i++] = (char)('0' + c->month % 10);
    out[i++] = '-';
    out[i++] = (char)('0' + (c->day / 10) % 10);
    out[i++] = (char)('0' + c->day % 10);
    out[i++] = ' ';
    out[i++] = (char)('0' + (c->hour / 10) % 10);
    out[i++] = (char)('0' + c->hour % 10);
    out[i++] = ':';
    out[i++] = (char)('0' + (c->minute / 10) % 10);
    out[i++] = (char)('0' + c->minute % 10);
    out[i++] = ':';
    out[i++] = (char)('0' + (c->second / 10) % 10);
    out[i++] = (char)('0' + c->second % 10);
    out[i] = 0;
}
