/* host_main.c - VX-OS on the PC (simulator / test bench).
 *
 * Runs the very same kernel, VM, MMU, filesystem, compiler and shell that
 * run on the board.  Only the port_* functions below differ:
 *   console -> stdin/stdout      time  -> GetTickCount / clock_gettime
 *   store   -> vxstore.img       gpio  -> RAM arrays
 *
 * Build:  build_host.bat      Run:  vxos.exe   or   vxos.exe < script.txt
 */
#include "vx.h"
#include "vx_sched.h"
#include "vx_kern.h"
#include "stdio.h"
#include "stdlib.h"
#include "string.h"

#ifdef _WIN32
#  include <windows.h>
#  include <io.h>
#  include <fcntl.h>
#  include <conio.h>
#  include <process.h>
#  define ISATTY(fd) _isatty(fd)
#else
#  include <unistd.h>
#  include <termios.h>
#  include <sys/select.h>
#  define ISATTY(fd) isatty(fd)
#endif

/* ============================== console ================================= */
static int   g_scripted;                 /* stdin is a pipe or a file    */
static int   g_pipe;                     /* driven live by another program */
static char  g_in[8192];
static volatile u32 g_in_len, g_in_pos;
static volatile int g_in_eof;

/* scripted run: slurp the whole script, then remember that input is spent */
static void host_read_all_stdin(void)
{
    size_t n;
    while (g_in_len < sizeof(g_in) &&
           (n = fread(g_in + g_in_len, 1, sizeof(g_in) - g_in_len, stdin)) > 0)
        g_in_len += (u32)n;
    g_in_eof = 1;
}

/* pipe run (VX_PIPE=1): a reader thread feeds the buffer as bytes arrive, so
 * a host program (tools/vxlink.py) can drive the simulator interactively. */
#ifdef _WIN32
static void pipe_reader(void *unused)
{
    int c;
    (void)unused;
    for (;;) {
        while (g_in_len >= sizeof(g_in)) { Sleep(1); }
        c = getc(stdin);
        if (c == EOF) { g_in_eof = 1; return; }
        g_in[g_in_len] = (char)c;
        g_in_len++;                      /* publish the byte after writing it */
    }
}
#endif

void port_console_putc(char c)
{
    fputc(c, stdout);
    fflush(stdout);
}

void port_console_write(const char *s)
{
    fputs(s, stdout);
    fflush(stdout);
}

void port_console_write_n(const char *s, u32 n)
{
    fwrite(s, 1, n, stdout);
    fflush(stdout);
}

int port_console_getc(void)
{
    if (g_scripted) {
        if (g_in_pos < g_in_len) return (u8)g_in[g_in_pos++];
        return -1;
    }
#ifdef _WIN32
    if (_kbhit()) {
        int c = _getch();
        if (c == 0 || c == 0xE0) { _getch(); return -1; }   /* ignore special keys */
        return c;
    }
    return -1;
#else
    {
        fd_set fds;
        struct timeval tv;
        char c;
        FD_ZERO(&fds);
        FD_SET(0, &fds);
        tv.tv_sec = 0; tv.tv_usec = 0;
        if (select(1, &fds, 0, 0, &tv) > 0 && read(0, &c, 1) == 1) return (u8)c;
        return -1;
    }
#endif
}

int port_console_busy(void)
{
    if (g_scripted) return g_in_pos >= g_in_len;
#ifdef _WIN32
    return !_kbhit();
#else
    return 1;
#endif
}

/* ================================ clock ================================= */
u32 port_time_ms(void)
{
#ifdef _WIN32
    return (u32)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (u32)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
#endif
}

static int any_task_alive(void);

void port_idle(void)
{
    /* Nothing is runnable.  If a task is only sleeping we let real time pass
     * (it wakes on the millisecond clock); with no tasks at all there is
     * nothing to wait for, so return at once. */
#ifdef _WIN32
    if (sched_runnable() == 0 && any_task_alive()) Sleep(1);
#endif
}

/* is any task slot still occupied?  (a sleeping task still has work to do) */
static int any_task_alive(void)
{
    u32 i;
    for (i = 0; i < VX_MAX_PROC; i++) {
        struct vx_proc *p = sched_slot(i);
        if (p && p->state != PS_FREE && p->state != PS_ZOMBIE) return 1;
    }
    return 0;
}

/* ============================ backing store ============================== */
static u8 g_store[VX_STORE_SIZE];
static int g_store_loaded;

static void store_open(void)
{
    FILE *f;
    size_t n;
    if (g_store_loaded) return;
    g_store_loaded = 1;
    f = fopen("vxstore.img", "rb");
    if (!f) return;                       /* fresh disk: fs_init() formats    */
    /* A short image file is legal: it is a store that has only ever been
     * written up to that offset.  Zero-fill the tail instead of throwing the
     * whole image away (throwing it away looks like a formatted disk). */
    n = fread(g_store, 1, VX_STORE_SIZE, f);
    if (n < VX_STORE_SIZE) memset(g_store + n, 0, VX_STORE_SIZE - n);
    fclose(f);
}

int port_store_read(u32 off, void *buf, u32 len)
{
    store_open();
    if (off + len > VX_STORE_SIZE) return -1;
    memcpy(buf, g_store + off, len);
    return 0;
}

int port_store_write(u32 off, const void *buf, u32 len)
{
    FILE *f;
    store_open();
    if (off + len > VX_STORE_SIZE) return -1;
    memcpy(g_store + off, buf, len);
    f = fopen("vxstore.img", "r+b");
    if (!f) f = fopen("vxstore.img", "wb");
    if (!f) return -1;
    fseek(f, (long)off, SEEK_SET);
    fwrite(buf, 1, len, f);
    fclose(f);
    return 0;
}

/* ================================ GPIO ================================== */
#define HOST_PINS 22
static int g_pin_mode[HOST_PINS];
static int g_pin_val[HOST_PINS];
static int g_pin_analog[HOST_PINS];

void port_gpio_mode(int pin, int mode)
{
    if (pin < 0 || pin >= HOST_PINS) return;
    g_pin_mode[pin] = mode;
}

void port_gpio_write(int pin, int val)
{
    if (pin < 0 || pin >= HOST_PINS) return;
    g_pin_val[pin] = val ? 1 : 0;            /* read it back with: PIN <n> */
}

int port_gpio_read(int pin)
{
    if (pin < 0 || pin >= HOST_PINS) return 0;
    return g_pin_val[pin];
}

int port_gpio_analog_read(int pin)
{
    if (pin < 0 || pin >= HOST_PINS) return 0;
    return g_pin_analog[pin] ? g_pin_analog[pin] : (g_pin_val[pin] ? 1023 : 0);
}

void port_gpio_analog_write(int pin, int val)
{
    if (pin < 0 || pin >= HOST_PINS) return;
    g_pin_analog[pin] = val;
    printf("  [gpio] pin %d pwm %d\n", pin, val);
    fflush(stdout);
}

void port_gpio_tone(int pin, int freq, int ms)
{
    printf("  [gpio] pin %d tone %d Hz for %d ms\n", pin, freq, ms);
    fflush(stdout);
}

int port_gpio_pin_count(void) { return HOST_PINS; }

/* =========================== I2C (simulated) ============================ */
/* One fake SSD1306 on bus 0, address 0x3C.  It does not merely swallow the
 * bytes: it keeps the display RAM they describe, so VX_OLEDDUMP=<file> can
 * write the panel out as ASCII art.  That is how the OLED driver gets tested
 * on a machine with no OLED attached - if a glyph is wrong you can see it. */
static u8  g_oled[8][128];
static int g_oled_page;
static int g_oled_col;

static void oled_dump(void)
{
    const char *path = getenv("VX_OLEDDUMP");
    FILE *f;
    int x, y;
    if (!path || !*path) return;
    f = fopen(path, "w");
    if (!f) return;
    for (y = 0; y < 64; y++) {
        for (x = 0; x < 128; x++)
            fputc(((g_oled[y >> 3][x] >> (y & 7)) & 1) ? '#' : '.', f);
        fputc('\n', f);
    }
    fclose(f);
}

int port_i2c_probe(int bus, int addr7)
{
    if (bus != 0) return -1;
    return (addr7 == 0x3C || addr7 == 0x32) ? 0 : -1;  /* panel + RTC */
}

/* ------------------------- fake SD2405 RTC (0x32) ------------------------ */
/* Registers 0x00..0x06 are the calendar in BCD and they really advance: the
 * driver's decoding runs on live data, and "RTC SET" can be tested in the
 * simulator.  The write-enable bits are honoured the way the chip does it,
 * so a driver that forgets the WRTC1/WRTC2/WRTC3 order fails here too. */
static u8  g_rtc[0x20];
static int g_rtc_ptr;
static u32 g_rtc_set_ms;
static u8 g_rtc_base[7];               /* the calendar as written/at start */

static u8 bcd_of(int v) { return (u8)(((v / 10) << 4) | (v % 10)); }
static int bin_of(u8 v) { return (v >> 4) * 10 + (v & 0x0F); }

static void rtc_init_sim(void)
{
    static const u8 boot[7] = { 0x00, 0x00, 0x92, 0x05, 0x25, 0x12, 0x26 }; /* 12:00:00 2026-12-25 */
    u32 i;
    for (i = 0; i < 0x20; i++) g_rtc[i] = 0;
    for (i = 0; i < 7; i++) { g_rtc[i] = boot[i]; g_rtc_base[i] = boot[i]; }
    g_rtc[0x0F] = 0x01;                /* CTR1: WRTC bits clear = protected */
    g_rtc_set_ms = port_time_ms();
}

static void rtc_sync(void)             /* recompute the calendar from elapsed ms */
{
    u32 el = (port_time_ms() - g_rtc_set_ms) / 1000u;
    int s = bin_of(g_rtc_base[0]) + (int)el;
    int mi = bin_of(g_rtc_base[1]) + s / 60;
    int h  = bin_of(g_rtc_base[2] & 0x3F) + mi / 60;
    int d  = bin_of(g_rtc_base[4]) + h / 24;
    int mo = bin_of(g_rtc_base[5]);
    int yr = bin_of(g_rtc_base[6]);
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    s %= 60; mi %= 60; h %= 24;
    while (d > mdays[(mo - 1) % 12]) { d -= mdays[(mo - 1) % 12]; if (++mo > 12) { mo = 1; if (++yr > 99) yr = 0; } }
    g_rtc[0] = bcd_of(s);
    g_rtc[1] = bcd_of(mi);
    g_rtc[2] = (u8)(bcd_of(h) | 0x80);
    g_rtc[3] = bcd_of((bin_of(g_rtc_base[3]) + (int)el / 86400) % 7);
    g_rtc[4] = bcd_of(d);
    g_rtc[5] = bcd_of(mo);
    g_rtc[6] = bcd_of(yr);
}

static int rtc_write_enabled(void)
{
    return (g_rtc[0x10] & 0x80) && (g_rtc[0x0F] & 0x84) == 0x84;
}

int port_i2c_write(int bus, int addr7, const void *buf, u32 len)
{
    const u8 *p = (const u8 *)buf;
    u32 i;
    if (bus != 0) return -1;
    if (addr7 == 0x32) {                       /* the fake RTC */
        if (!len) return 0;
        if (len == 1) { g_rtc_ptr = p[0] & 0x1F; return 0; }
        g_rtc_ptr = p[0] & 0x1F;               /* first byte is the pointer */
        for (i = 1; i < len; i++) {
            int reg = (g_rtc_ptr + (int)i - 1) & 0x1F;
            if (reg <= 0x06 || reg == 0x12) {  /* calendar + TTF need WRTC */
                if (!rtc_write_enabled()) continue;
                g_rtc[reg] = p[i];
                if (reg <= 0x06) {
                    g_rtc_base[reg] = (reg == 2) ? (u8)(p[i] & 0x3F) : p[i];
                    if (reg == 0) g_rtc_set_ms = port_time_ms();
                }
            } else {
                g_rtc[reg] = p[i];             /* control registers */
            }
        }
        return 0;
    }
    if (addr7 != 0x3C) return -1;              /* no ACK */
    if (!len) return 0;
    if (p[0] == 0x00) {                        /* command stream */
        for (i = 1; i < len; i++) {
            if ((p[i] & 0xF0) == 0xB0) g_oled_page = p[i] & 7;
            else if ((p[i] & 0xF0) == 0x00) g_oled_col = (g_oled_col & 0xF0) | (p[i] & 0x0F);
            else if ((p[i] & 0xF0) == 0x10) g_oled_col = (g_oled_col & 0x0F) | ((p[i] & 0x0F) << 4);
        }
    } else if (p[0] == 0x40) {                 /* display data */
        for (i = 1; i < len && g_oled_col < 128; i++)
            g_oled[g_oled_page & 7][g_oled_col++] = p[i];
        oled_dump();
    }
    return 0;
}

int port_i2c_read(int bus, int addr7, void *buf, u32 len)
{
    u8 *o = (u8 *)buf;
    u32 i;
    if (bus == 0 && addr7 == 0x32) {           /* the fake RTC answers */
        rtc_sync();
        /* like the real SD2405AL, a read always starts at register 0x00 no
         * matter what pointer was written (measured on the chip) - so a
         * driver that read-modify-writes a control register with a directed
         * single-byte read breaks here first, not on the board */
        for (i = 0; i < len; i++) o[i] = g_rtc[i & 0x1F];
        return 0;
    }
    (void)addr7;
    return -1;                                 /* an SSD1306 never talks back */
}

/* ========================== DHT22 (simulated) =========================== */
/* A fixed plausible sample - 30.0 % and 20.0 C - with the checksum computed
 * live, so the driver's checksum and scaling code really runs. */
#define HOST_DHT_PIN 7

int port_dht_raw(int pin, u8 out[5])
{
    if (pin != HOST_DHT_PIN) return -1;        /* only pin 7 has a sensor */
    out[0] = (u8)(300 >> 8);
    out[1] = (u8)(300 & 0xFF);
    out[2] = (u8)(200 >> 8);
    out[3] = (u8)(200 & 0xFF);
    out[4] = (u8)(out[0] + out[1] + out[2] + out[3]);
    return 0;
}

/* ================================ halt ================================== */
/* The simulator runs on the host's multi-megabyte stack, so there is nothing
 * to measure: 0 tells the shell to skip the headroom line. */
u32 port_stack_free(void) { return 0; }
u32 port_stack_total(void) { return 0; }
u32 port_stack_now(void) { return 0; }

void port_halt(const char *msg)
{
    printf("\n*** %s ***\n", msg);
    fflush(stdout);
    exit(0);
}

/* ================================= main ================================= */
static u32 g_idle;

int main(int argc, char **argv)
{
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    (void)argc; (void)argv;

    g_scripted = !ISATTY(_fileno(stdin));
    g_pipe = (getenv("VX_PIPE") != 0);
    if (g_scripted && !g_pipe) host_read_all_stdin();
#ifdef _WIN32
    if (g_pipe) _beginthread(pipe_reader, 0, 0);
#else
    if (g_pipe) { fprintf(stderr, "VX_PIPE is only implemented for the Windows build\n"); return 2; }
#endif

    rtc_init_sim();
    os_init();

    for (;;) {
        int quiet;
        os_poll();
        /* a scripted run has no more input once the script is consumed; a pipe
         * run keeps waiting for the next command until the host closes stdin */
        if (g_pipe) quiet = g_in_eof && g_in_pos >= g_in_len;
        else        quiet = g_scripted && g_in_pos >= g_in_len;
        if (quiet && !sh_busy() && sched_runnable() == 0 && !any_task_alive()) {
            if (++g_idle > 5000) break;
            if (getenv("VX_DEBUG") && (g_idle % 1000) == 0) {
                printf("[dbg] idle=%u in=%u/%u busy=%d runnable=%d alive=%d\n",
                       g_idle, g_in_pos, g_in_len, sh_busy(), sched_runnable(),
                       any_task_alive());
                fflush(stdout);
            }
        } else {
            g_idle = 0;
        }
#ifdef _WIN32
        if (g_pipe && !quiet) Sleep(1);   /* do not spin the CPU between commands */
#endif
    }
    return 0;
}
