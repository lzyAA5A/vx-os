/* kernel.c - output helpers, the console line editor and the kernel loop.
 *
 * The kernel loop is: pump the console, run one VM time slice, service the
 * shell.  Everything is single threaded and non blocking, so the shell stays
 * responsive while VM tasks run - that is what makes the multitasking look
 * like a real (tiny) operating system from the prompt.
 */
#include "vx.h"
#include "vx_kern.h"
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_fs.h"
#include "vx_vm.h"          /* swap_init() lives with the MMU */
#include "vx_ext.h"

/* ------------------------------------------------------------- output --- */
void k_putc(char c) { port_console_putc(c); }

void k_puts(const char *s) { port_console_write(s); }

void k_crlf(void) { k_putc('\r'); k_putc('\n'); }
void k_newline(void) { k_crlf(); }

void k_putuint(u32 v)
{
    char buf[12];
    int n = 0;
    if (v == 0) { k_putc('0'); return; }
    while (v && n < 11) { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0) k_putc(buf[--n]);
}

void k_putint(i32 v)
{
    if (v < 0) { k_putc('-'); k_putuint((u32)(-(v + 1)) + 1u); return; }
    k_putuint((u32)v);
}

void k_puthex4(u32 v)
{
    static const char h[] = "0123456789ABCDEF";
    int i;
    for (i = 12; i >= 0; i -= 4) k_putc(h[(v >> i) & 0xF]);
}

void k_puthex2(u32 v)
{
    static const char h[] = "0123456789ABCDEF";
    k_putc(h[(v >> 4) & 0xF]);
    k_putc(h[v & 0xF]);
}

void k_puthex(u32 v)
{
    static const char h[] = "0123456789ABCDEF";
    int i;
    for (i = 28; i >= 0; i -= 4) k_putc(h[(v >> i) & 0xF]);
}

void k_putpad(i32 v, int width)
{
    char tmp[12];
    int n = 0, i;
    u32 u;
    if (v < 0) { k_putc('-'); u = (u32)(-(v + 1)) + 1u; width--; }
    else u = (u32)v;
    do { tmp[n++] = (char)('0' + (u % 10u)); u /= 10u; } while (u && n < 11);
    for (i = n; i < width; i++) k_putc(' ');
    while (n > 0) k_putc(tmp[--n]);
}

/* ------------------------------------------------------------- strings --- */
u32 ks_len(const char *s)
{
    u32 n = 0;
    while (s && s[n]) n++;
    return n;
}

int ks_cmp(const char *a, const char *b)
{
    while (*a && *b) {
        if (*a != *b) return (int)(u8)*a - (int)(u8)*b;
        a++; b++;
    }
    return (int)(u8)*a - (int)(u8)*b;
}

static char upc(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

int ks_ieq(const char *a, const char *b)
{
    while (*a && *b) {
        if (upc(*a) != upc(*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

int ks_starts(const char *s, const char *prefix)
{
    while (*prefix) {
        if (!*s || upc(*s) != upc(*prefix)) return 0;
        s++; prefix++;
    }
    return 1;
}

void ks_copy(char *dst, const char *src, u32 max)
{
    u32 i = 0;
    if (!max) return;
    while (src && src[i] && i + 1 < max) { dst[i] = src[i]; i++; }
    dst[i] = 0;
}

void ks_cat(char *dst, const char *src, u32 max)
{
    u32 n = ks_len(dst);
    ks_copy(dst + n, src, (max > n) ? max - n : 0);
}

u32 ks_atou(const char *s)
{
    u32 v = 0;
    int any = 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        while (*s) {
            char c = *s;
            int d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
            else break;
            v = v * 16u + (u32)d;
            any = 1;
            s++;
        }
        return any ? v : 0;
    }
    while (*s >= '0' && *s <= '9') { v = v * 10u + (u32)(*s - '0'); any = 1; s++; }
    return any ? v : 0;
}

/* ------------------------------------------------------- console editor --- */
#define LINE_MAX 96
static char g_line[LINE_MAX];
static u32  g_line_len;
static int  g_have_line;

int sh_echo_on = 1;

static void console_poll(void)
{
    int c;

    /* one complete line is already waiting to be run: do not eat more input
     * into the same buffer (that would glue two lines together) */
    if (g_have_line) return;

    while ((c = port_console_getc()) >= 0) {
        if (c == '\r' || c == '\n') {
            k_crlf();
            g_line[g_line_len] = 0;
            g_have_line = 1;
            return;                       /* one line per poll keeps things even */
        }
        if (c == 8 || c == 127) {         /* backspace */
            if (g_line_len) {
                g_line_len--;
                k_puts("\b \b");
            }
            continue;
        }
        if (c == 3) {                     /* Ctrl-C: drop the line */
            k_puts("^C");
            k_crlf();
            g_line_len = 0;
            k_puts("VX:\\>");
            continue;
        }
        if (c >= 32 && g_line_len + 1 < LINE_MAX) {
            g_line[g_line_len++] = (char)c;
            k_putc((char)c);
        }
    }
}

int console_line_ready(void) { return g_have_line; }

const char *console_take_line(void)
{
    g_have_line = 0;
    g_line_len  = 0;          /* the text stays readable until the next keystroke */
    return g_line;
}

void console_reset_line(void)
{
    g_have_line = 0;
    g_line_len = 0;
    g_line[0] = 0;
}

/* ================================ kernel ================================= */
static void autoexec_line(char *line, u32 k)
{
    line[k] = 0;
    if (!k || line[0] == ';' || line[0] == ':') return;
    k_puts("AUTO> ");
    k_puts(line);
    k_crlf();
    sh_quiet(1);
    sh_line(line);
    sh_quiet(0);
}

static void run_autoexec(void)
{
    u32 pos = 0, k = 0;
    char line[LINE_MAX];
    u8 idx;
    struct vx_file *e;

    if (fs_resolve("VXAUTO.BAT", &idx) != 0 || fs_is_dir(idx)) return;
    e = fs_ent(idx);
    if (!e) return;

    /* Streamed one byte at a time.  An earlier version slurped the file into a
     * 96-byte buffer (LINE_MAX), which silently cut VXAUTO.BAT off after about
     * four lines - a whole swap demo just stopped halfway with no error. */
    while (pos < e->size) {
        char c;
        if (fs_getc(idx, pos++, &c) != 0) break;
        if (c == '\r') continue;
        if (c == '\n') { autoexec_line(line, k); k = 0; continue; }
        if (k + 1 < sizeof(line)) line[k++] = c;
    }
    autoexec_line(line, k);                 /* last line without a newline */
}

void os_init(void)
{
    k_crlf();
    k_puts(VX_BANNER);
    k_crlf();
    k_puts("Cortex-M4F 48MHz | 32KB SRAM | ");
    k_putuint(VX_PHYS_PAGES);
    k_puts(" x 1KB frames | ");
    k_putuint(VX_VIRT_PAGES);
    k_puts(" page VA per task");
    k_crlf();

    fs_init();
    swap_init();
    sched_init();
    vx_syslib_init();
    ext_init();
    sh_init();

    k_puts("filesystem: ");
    k_putuint(fs_free_bytes());
    k_puts(" bytes free, ");
    k_putuint(fs_nent());
    k_puts(" entries, ");
    k_putuint(ext_count());
    k_puts(" extensions");
    k_crlf();

    run_autoexec();
    sh_prompt();
}

void os_poll(void)
{
    /* while a foreground task owns the console the shell does not read input:
     * keystrokes stay in the port's buffer and are picked up when it is done */
    if (!sh_busy()) console_poll();

    if (console_line_ready() && !sh_busy()) {
        const char *line = console_take_line();
        sh_line(line);
        if (!sh_quiet_on() && !sh_busy()) sh_prompt();
    }

    sched_step();
    sh_poll();
    sched_reap();
}
