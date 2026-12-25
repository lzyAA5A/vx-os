/* port_stub.c - minimal port layer for host tools (cctest.exe): stdout only,
 * no GPIO, an in-RAM filesystem store. */
#include "vx.h"
#include <stdio.h>
#include <string.h>

void port_console_putc(char c) { fputc(c, stdout); }
void port_console_write(const char *s) { fputs(s, stdout); }
void port_console_write_n(const char *s, u32 n) { fwrite(s, 1, n, stdout); }
int  port_console_getc(void) { return -1; }
int  port_console_busy(void) { return 1; }
u32  port_time_ms(void) { return 0; }
void port_idle(void) {}

static u8 g_store[VX_STORE_SIZE];
int port_store_read(u32 off, void *buf, u32 len)
{
    if (off + len > VX_STORE_SIZE) return -1;
    memcpy(buf, g_store + off, len);
    return 0;
}
int port_store_write(u32 off, const void *buf, u32 len)
{
    if (off + len > VX_STORE_SIZE) return -1;
    memcpy(g_store + off, buf, len);
    return 0;
}
void port_gpio_mode(int pin, int mode) { (void)pin; (void)mode; }
void port_gpio_write(int pin, int val) { printf("  [gpio] %d<-%d\n", pin, val); }
int  port_gpio_read(int pin) { (void)pin; return 0; }
int  port_gpio_analog_read(int pin) { (void)pin; return 0; }
void port_gpio_analog_write(int pin, int val) { printf("  [gpio] %d pwm %d\n", pin, val); }
void port_gpio_tone(int pin, int f, int ms) { printf("  [gpio] %d tone %d/%d\n", pin, f, ms); }
int  port_gpio_pin_count(void) { return 22; }
/* no I2C bus and no sensor in the cctest stub: the console prints what the
 * VM does, which is all the compiler tests need */
int  port_i2c_probe(int bus, int addr7) { (void)bus; (void)addr7; return -1; }
int  port_i2c_write(int bus, int addr7, const void *b, u32 n) { (void)bus; (void)addr7; (void)b; (void)n; return -1; }
int  port_i2c_read(int bus, int addr7, void *b, u32 n) { (void)bus; (void)addr7; (void)b; (void)n; return -1; }
int  port_dht_raw(int pin, u8 out[5]) { (void)pin; (void)out; return -1; }
/* host tools have no fixed stack region to measure */
u32  port_stack_free(void) { return 0; }
u32  port_stack_total(void) { return 0; }
u32  port_stack_now(void) { return 0; }
void port_halt(const char *msg) { printf("HALT: %s\n", msg); }
