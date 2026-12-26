/* shell.c - the DOS-flavoured command interpreter.
 *
 * The shell is not a blocking program: every command returns immediately.
 * Commands that start a task (RUN, EXT) leave the console to that task and
 * the shell keeps polling it from sh_poll() until it finishes. */
#include "vx_kern.h"
#include "vx_fs.h"
#include "vx_vm.h"          /* swap accounting for MEM / SWAP */
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_ext.h"
#include "vx_cc.h"
#include "vx_img.h"
#include "vx_xfer.h"
#include "vx_dev.h"

/* ------------------------------------------------------------------ state --- */
static void err(const char *msg);
static void err2(const char *msg, const char *arg);

static int  g_busy;                 /* a foreground task owns the console   */
static int  g_fg_pid = -1;
static int  g_quiet;                /* suppress chatter (autoexec, tests)    */
static char g_cwd[20];              /* "" or "SUB\" (trailing separator)     */
/* Source text / file staging buffer.  Every CC, RUN and EXT BUILD path loads
 * the whole file through here, so this is the largest C file the on-board
 * compiler can accept (the image it produces must also fit cc_scratch(), see
 * CC_IMG_MAX).  It was tried at 2 KB: the FSP stops linking with "heap arena
 * below 1 KB - the EEPROM page cannot be allocated", because the store's
 * 1 KB page buffer is allocated from the heap on every read_block().  So the
 * buffer stays at 1 KB and load_source() refuses an oversized file instead of
 * compiling a truncated copy - a truncated program fails deep inside the
 * parser and tells the user nothing.  Comments count against this limit. */
static char g_src[1024];
static char g_path[40];
static char g_paste[24];            /* "COPY CON file" input mode target     */

int sh_quiet_on(void) { return g_quiet; }
void sh_quiet(int on) { g_quiet = on ? 1 : 0; }
int  sh_busy(void)    { return g_busy; }

void sh_init(void)
{
    g_busy = 0;
    g_fg_pid = -1;
    g_quiet = 0;
    g_cwd[0] = 0;
    g_paste[0] = 0;
}

/* COPY CON <file>: every following line is appended to the file until a line
 * that holds a single '.' - the DOS-style way to type a program in. */
static void paste_line(const char *line)
{
    char buf[110];
    if (line[0] == '.' && line[1] == 0) {
        g_paste[0] = 0;
        k_puts("end of input\r\n");
        return;
    }
    ks_copy(buf, line, sizeof(buf) - 2);
    ks_cat(buf, "\n", sizeof(buf));
    if (fs_append_file(g_paste, buf, ks_len(buf)) != 0) {
        g_paste[0] = 0;
        err("cannot write file - disk full?");
    }
}

void sh_prompt(void)
{
    u32 n = ks_len(g_cwd);
    k_puts("VX:\\");
    if (n) {
        /* g_cwd ends with a separator - do not print it twice */
        u32 i;
        for (i = 0; i < n; i++)
            if (!(i + 1 == n && g_cwd[i] == '\\')) k_putc(g_cwd[i]);
    }
    k_puts(">");
}

/* --------------------------------------------------------------- helpers --- */
static void join_path(const char *arg, char *out, u32 max)
{
    out[0] = 0;
    if (!arg) arg = "";
    while (*arg == ' ') arg++;
    if (arg[0] == '\\' || arg[0] == '/') { ks_copy(out, arg + 1, max); return; }
    if (g_cwd[0]) ks_copy(out, g_cwd, max);
    ks_cat(out, arg, max);
}

static u32 split_args(char *line, char *tok[], u32 max)
{
    u32 n = 0;
    char *p = line;
    while (*p && n < max) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        tok[n++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) *p++ = 0;
    }
    return n;
}

static char up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

static int ends_with(const char *s, const char *suffix)
{
    u32 ls = ks_len(s), lf = ks_len(suffix), i;
    if (lf == 0 || lf > ls) return 0;
    for (i = 0; i < lf; i++)
        if (up(s[ls - lf + i]) != up(suffix[i])) return 0;
    return 1;
}

static void put_name83(const char *name)
{
    u32 i, n = ks_len(name), dot = n;
    for (i = 0; i < n; i++) if (name[i] == '.') { dot = i; break; }
    for (i = 0; i < dot && i < 8; i++) k_putc(name[i]);
    for (i = dot; i < 8; i++) k_putc(' ');
    k_putc(' ');
    if (dot < n) {
        for (i = dot + 1; i < n && i <= dot + 3; i++) k_putc(name[i]);
    } else {
        k_putc(' '); k_putc(' '); k_putc(' ');
    }
}

static void err(const char *msg)
{
    k_puts("error: ");
    k_puts(msg);
    k_crlf();
}

static void err2(const char *msg, const char *arg)
{
    k_puts("error: ");
    k_puts(msg);
    k_puts(arg);
    k_crlf();
}

/* --------------------------------------------------------------- commands --- */
static void cmd_help(void)
{
    static const char *tbl[] = {
        "DIR [path]        list the current directory   (DIR /M = for host tools)",
        "CD <dir>          change directory        (CD alone shows the path)",
        "MD <dir>          make a directory        RD <dir>   remove it",
        "TYPE <file>       dump a text file        DEL <file> erase a file",
        "COPY <a> <b>      copy a file             REN <a> <b> rename a file",
        "COPY CON <f>      type a new text file in, end it with a line holding .",
        "PUT <file>        receive a file from the host PC (XMODEM-CRC, 128B blocks)",
        "GET <file>        send a file to the host PC    (same protocol, other way)",
        "ECHO <text>       print text",
        "CC <file.c> [out] compile a C program to a .VX image",
        "RUN <file>        run a .C (compiled on the fly) or a .VX image",
        "START <file>      run it in the background, shell stays usable",
        "PS                list tasks              KILL <pid> stop a task",
        "MEM               memory map and page accounting",
        "SWAP [pages]      reserve disk blocks as swap (SWAP alone shows, 0 frees)",
        "PIN <n> [IN|OUT|UP|ON|OFF|PWM <v>]   digital pins (PIN <n> reads)",
        "AR <n>            analog read (0..1023)   AW <n> <v>  analog write",
        "TONE <n> <hz> [ms]  square wave on a pin   PINS        pin count",
        "I2C [bus]         scan an I2C bus (0 = A4/A5, 1 = Qwiic) for devices",
        "OLED [CLS | <row> <text> | <text>]  drive the SSD1306 (no args = status)",
        "DHT [pin]         read a DHT22 (default pin 7): temperature and humidity",
        "RTC               read the SD2405 RTC at 0x32 (RTC SET YYYY-MM-DD HH:MM:SS)",
        "EXT LIST          installed libraries     EXT BUILD <f.c> [name]",
        "EXT INSTALL <f>   load a prebuilt .EXT    EXT DEL <name>  unload",
        "API               list the native library (callable from C programs)",
        "TIME              uptime in ms            SLEEP <ms>  pause the shell",
        "FORMAT            erase the filesystem    REBOOT      restart the board",
        "CLS               clear the screen        VER         version",
        "HELP              this text",
    };
    u32 i;
    for (i = 0; i < VX_ARRAY_LEN(tbl); i++) { k_puts("  "); k_puts(tbl[i]); k_crlf(); }
}

static void cmd_dir(const char *arg)
{
    u8 dir = FS_ROOT, i;
    u32 files = 0, bytes = 0;
    int machine = 0;

    /* DIR /M: one "NAME size F|D" line per entry - for the host tools */
    if (arg && arg[0] == '/' && (up(arg[1]) == 'M')) { machine = 1; arg = 0; }

    join_path(arg, g_path, sizeof(g_path));
    if (g_path[0] && fs_dir_index(g_path, &dir) != 0) {
        err2("no such directory: ", arg ? arg : "");
        return;
    }
    k_puts("\r\n Directory of \\");
    if (dir != FS_ROOT) {
        char pb[24];
        k_puts(fs_path_of(dir, pb, sizeof(pb)));
    }
    k_crlf();
    k_crlf();

    for (i = 0; i < fs_nent(); i++) {
        struct vx_file *f = fs_ent(i);
        if (!f || f->parent != dir) continue;
        if (machine) {
            k_puts(f->name);
            k_putc(' ');
            k_putuint((f->attr & FS_ATTR_DIR) ? 0u : (u32)f->size);
            k_puts((f->attr & FS_ATTR_DIR) ? " D" : " F");
            k_crlf();
            if (!(f->attr & FS_ATTR_DIR)) { bytes += f->size; files++; }
            continue;
        }
        k_putc(' ');
        put_name83(f->name);
        if (f->attr & FS_ATTR_DIR) {
            k_puts("  <DIR>");
        } else {
            k_putpad((i32)f->size, 8);
            bytes += f->size;
            files++;
        }
        k_crlf();
    }
    if (machine) k_putc('#');
    else k_crlf();
    k_putuint(files);
    k_puts(" file(s)  ");
    k_putuint(bytes);
    k_puts(" bytes  ");
    k_putuint(fs_free_bytes());
    k_puts(" free");
    k_crlf();
}

static void cmd_cd(const char *arg)
{
    u8 d;
    if (!arg || !*arg) {
        k_puts("\\"); k_puts(g_cwd); k_crlf();
        return;
    }
    join_path(arg, g_path, sizeof(g_path));
    if (fs_dir_index(g_path, &d) != 0) { err2("no such directory: ", arg); return; }
    if (d == FS_ROOT) g_cwd[0] = 0;
    else fs_path_of(d, g_cwd, sizeof(g_cwd));
}

static void cmd_type(const char *arg)
{
    u8 idx, ch;
    u32 pos = 0;
    join_path(arg, g_path, sizeof(g_path));
    if (fs_resolve(g_path, &idx) != 0) { err2("file not found: ", arg); return; }
    if (fs_is_dir(idx)) { err("that is a directory"); return; }
    while (fs_getc(idx, pos, &ch) == 0) {
        if (ch == '\r') { pos++; continue; }
        if (ch == '\n') { k_crlf(); pos++; continue; }
        k_putc((char)ch);
        pos++;
    }
    k_crlf();
}

/* compile g_src (n bytes) into cc_scratch(); returns image length or -1 */
static int shell_cc(u32 n)
{
    int len = cc_compile(g_src, n, cc_scratch(), cc_scratch_size());
    if (len < 0) {
        k_puts("error: line ");
        k_putuint(cc_error_line());
        k_puts(": ");
        k_puts(cc_error());
        k_crlf();
        return -1;
    }
    return len;
}

static int load_source(const char *arg)
{
    u32 n = 0;
    u8 idx;
    join_path(arg, g_path, sizeof(g_path));
    if (fs_resolve(g_path, &idx) != 0) { err2("file not found: ", arg); return -1; }
    if (fs_is_dir(idx)) { err2("that is a directory: ", arg); return -1; }
    if (fs_file_size(g_path) > sizeof(g_src) - 1) {
        err2("source file too large for the compiler: ", arg);
        k_puts("  it is "); k_putuint(fs_file_size(g_path));
        k_puts(" bytes, the limit is "); k_putuint((u32)sizeof(g_src) - 1);
        k_puts(" (shorten it or trim the comments)\r\n");
        return -1;
    }
    if (fs_read_file(g_path, g_src, sizeof(g_src) - 1, &n) != 0) {
        err("cannot read file");
        return -1;
    }
    g_src[n] = 0;
    return (int)n;
}

/* spawn a task from an image in cc_scratch(); foreground flag = keep console */
static int spawn_image(const char *name, int len, int fg)
{
    int pid = sched_spawn(name, cc_scratch(), (u32)len, 0);
    if (pid < 0) {
        switch (pid) {
        case -1: err("no free task slot"); break;
        case -2: err("bad program image"); break;
        case -3: err("program calls an unknown library function"); break;
        case -4:
            /* every 1 KB frame is spoken for: say what to do about it */
            err("out of memory frames");
            k_puts("  every frame is mapped - KILL a task (PS), or reserve swap"
                   " space with SWAP <pages> and try again\r\n");
            break;
        case -5: err("program code too large"); break;
        default: err("cannot start task"); break;
        }
        return -1;
    }
    k_puts("[pid ");
    k_putuint((u32)pid);
    k_puts("] ");
    k_puts(name);
    k_puts(fg ? " started" : " started in background");
    k_crlf();
    if (fg) { g_busy = 1; g_fg_pid = pid; }
    return pid;
}

static void cmd_run(const char *arg, int fg)
{
    char name[10];
    int len;
    u32 k;

    if (!arg) { err("usage: RUN <file.c|file.vx>"); return; }

    /* derive the task name from the file name, without the suffix */
    {
        const char *base = arg, *p = arg;
        u32 i = 0;
        while (*p) { if (*p == '\\' || *p == '/') base = p + 1; p++; }
        while (base[i] && base[i] != '.' && i + 1 < sizeof(name)) { name[i] = base[i]; i++; }
        name[i] = 0;
        k = i;
    }
    (void)k;

    if (ends_with(arg, ".C")) {
        int n = load_source(arg);
        if (n < 0) return;
        len = shell_cc((u32)n);
        if (len < 0) return;
        spawn_image(name, len, fg);
        return;
    }

    /* a .VX image (the suffix may be omitted) */
    {
        u32 n = 0;
        u8 idx;
        join_path(arg, g_path, sizeof(g_path));
        if (fs_resolve(g_path, &idx) != 0) {
            char alt[48];
            ks_copy(alt, g_path, sizeof(alt));
            if (ends_with(g_path, ".VX")) { err2("file not found: ", arg); return; }
            ks_cat(alt, ".VX", sizeof(alt));
            if (fs_resolve(alt, &idx) != 0) {
                ks_copy(alt, g_path, sizeof(alt));
                ks_cat(alt, ".C", sizeof(alt));
                if (fs_resolve(alt, &idx) != 0) { err2("file not found: ", arg); return; }
                ks_copy(g_path, alt, sizeof(g_path));
                {
                    int rn = load_source(g_path);
                    if (rn < 0) return;
                    len = shell_cc((u32)rn);
                    if (len < 0) return;
                    spawn_image(name, len, fg);
                    return;
                }
            }
            ks_copy(g_path, alt, sizeof(g_path));
        }
        if (fs_is_dir(idx)) { err2("that is a directory: ", arg); return; }
        if (fs_read_file(g_path, cc_scratch(), cc_scratch_size(), &n) != 0) {
            err("cannot read image");
            return;
        }
        spawn_image(name, (int)n, fg);
    }
}

static void cmd_cc(const char *arg1, const char *arg2)
{
    int n, len;
    char out[16];
    if (!arg1) { err("usage: CC <file.c> [file.vx]"); return; }
    n = load_source(arg1);
    if (n < 0) return;
    len = shell_cc((u32)n);
    if (len < 0) return;

    if (arg2) {
        ks_copy(out, arg2, sizeof(out));
    } else {
        const char *base = arg1, *p = arg1;
        u32 i = 0;
        while (*p) { if (*p == '\\' || *p == '/') base = p + 1; p++; }
        while (base[i] && base[i] != '.' && i + 1 < sizeof(out) - 4) { out[i] = base[i]; i++; }
        out[i] = 0;
        ks_cat(out, ".VX", sizeof(out));
    }
    join_path(out, g_path, sizeof(g_path));
    if (fs_write_file(g_path, cc_scratch(), (u32)len) != 0) {
        err("cannot write image (disk full?)");
        return;
    }
    k_puts("compiled: ");
    k_puts(g_path);
    k_puts("  ");
    k_putuint((u32)len);
    k_puts(" bytes");
    k_crlf();
}

static void cmd_ps(void)
{
    u32 i;
    k_puts(" PID  STATE    NAME       PC         STEPS\r\n");
    for (i = 0; i < VX_MAX_PROC; i++) {
        struct vx_proc *p = sched_slot(i);
        if (!p || p->state == PS_FREE) continue;
        k_putc(' '); k_putpad((i32)p->pid, 4); k_puts("  ");
        switch (p->state) {
        case PS_READY:   k_puts("ready   "); break;
        case PS_RUNNING: k_puts("running "); break;
        case PS_SLEEP:   k_puts("sleep   "); break;
        case PS_WAIT:    k_puts("wait    "); break;
        case PS_ZOMBIE:  k_puts("zombie  "); break;
        default:         k_puts("?       "); break;
        }
        {
            u32 n = ks_len(p->name);
            k_puts(p->name);
            for (; n < 10; n++) k_putc(' ');
        }
        k_puts(" 0x"); k_puthex(p->vm.pc);
        k_puts("  "); k_putuint(p->total);
        k_crlf();
    }
    k_puts("ticks: "); k_putuint(sched_ticks());
    k_puts("  quantum: "); k_putuint(VX_QUANTUM);
    k_crlf();
}

static void cmd_mem(void)
{
    u32 i, used = 0, mapped = 0;
    for (i = 0; i < VX_MAX_PROC; i++) {
        struct vx_proc *p = sched_slot(i);
        if (!p || p->state == PS_FREE) continue;
        used++;
        { u32 k; for (k = 0; k < VX_VIRT_PAGES; k++) if (p->mmu.pte[k] & 0xFFFF) mapped++; }
    }
    k_puts("virtual: "); k_putuint(VX_VIRT_PAGES);
    k_puts(" x 1KB per task (VA 0x00000000-0x0000FFFF)\r\n");
    k_puts("  code   0x0000  "); k_putuint(VX_CODE_PAGES);  k_puts(" pages  R+X (write faults)\r\n");
    k_puts("  rodata 0x1000  "); k_putuint(VX_RO_PAGES);    k_puts(" pages  R   (no write, no exec)\r\n");
    k_puts("  data   0x1800  "); k_putuint(VX_DATA_PAGES);  k_puts(" pages  R+W\r\n");
    k_puts("  heap   0x2800  "); k_putuint(VX_HEAP_PAGES);  k_puts(" pages  R+W mapped on demand\r\n");
    k_puts("  stack  0x"); k_puthex4(VX_STACK_PAGE0 << VX_PAGE_SHIFT);
    k_puts("  "); k_putuint(VX_STACK_PAGES); k_puts(" pages  R+W\r\n");
    k_puts("physical: "); k_putuint(VX_PHYS_PAGES);
    k_puts(" x 1KB frames, "); k_putuint(vx_phys_pages_free());
    k_puts(" free\r\n");
    k_puts("tasks: "); k_putuint(used);
    k_puts(" / "); k_putuint(VX_MAX_PROC);
    k_puts("  mapped pages: "); k_putuint(mapped);
    k_crlf();
    k_puts("filesystem: "); k_putuint(fs_used_bytes());
    k_puts(" / "); k_putuint(VX_NBLOCK * VX_BLOCK);
    k_puts(" bytes in use\r\n");
    /* Swap: pages parked in filesystem blocks so their frames can be reused. */
    {
        u32 sp = swap_slots();
        if (sp) {
            k_puts("swap: "); k_putuint(swap_used());
            k_puts(" of "); k_putuint(sp);
            k_puts(" pages out ("); k_putuint(swap_out_count());
            k_puts(" pushed / "); k_putuint(swap_in_count());
            k_puts(" pulled back)\r\n");
        } else {
            k_puts("swap: off (SWAP <pages> reserves disk space for it)\r\n");
        }
    }
    /* Native stack headroom (board only): the kernel is a plain C program, so
     * C code calls the VM, the compiler and the transfer code on the same
     * hardware stack the Arduino core uses.  Knowing how much is left turns
     * "it reset itself" into a number. */
    {
        u32 sf = port_stack_free(), st = port_stack_total();
        if (sf && st) {
            k_puts("native stack: "); k_putuint(sf);
            k_puts(" bytes free, high-water "); k_putuint(st - sf);
            k_puts(" of "); k_putuint(st);
            k_puts(" used, sp 0x"); k_puthex(port_stack_now());
            k_crlf();
        }
    }
    k_puts("uptime: "); k_putuint(port_time_ms() / 1000u);
    k_puts("s\r\n");
}

static void cmd_swap(char *t[], u32 n)
{
    u32 i, freeblk = 0;
    if (n >= 2) {
        u32 want = ks_atou(t[1]);
        if (swap_used()) {
            /* pages are still parked on the swap device: handing the blocks
             * back now would leave those page-table entries pointing at
             * nothing and the task would trap on its next touch. */
            k_puts("error: "); k_putuint(swap_used());
            k_puts(" page(s) are still swapped out - let the tasks run so they");
            k_puts(" come back, or KILL them first\r\n");
            return;
        }
        if (want == 0) {
            swap_release();
            k_puts("swap released, its blocks are back in the filesystem\r\n");
            return;
        }
        if (swap_reserve(want) != 0) {
            /* say how much would have fit: 8 blocks per page */
            for (i = 0; i < VX_NBLOCK; i++) if (!fs_blk_used((int)i)) freeblk++;
            k_puts("error: not enough free disk for ");
            k_putuint(want); k_puts(" swap page(s); ");
            k_putuint(freeblk / 8u); k_puts(" would fit\r\n");
            return;
        }
        k_puts("swap on: "); k_putuint(swap_slots());
        k_puts(" page(s), "); k_putuint(swap_reserved_bytes());
        k_puts(" bytes of disk\r\n");
        k_puts("  ("); k_putuint(swap_slots() > 1 ? swap_slots() - 1u : 0u);
        k_puts(" usable at a time - one slot stays free so a page can always be");
        k_puts(" paged back in)\r\n");
        return;
    }
    k_puts("swap slots: "); k_putuint(swap_slots());
    k_puts(" ("); k_putuint(swap_reserved_bytes()); k_puts(" bytes of disk)\r\n");
    k_puts("pages out:  "); k_putuint(swap_used()); k_crlf();
    k_puts("pushed out: "); k_putuint(swap_out_count());
    k_puts("  pulled back: "); k_putuint(swap_in_count()); k_crlf();
    if (swap_bad_count()) { k_puts("stale entries: "); k_putuint(swap_bad_count()); k_crlf(); }
    k_puts("frames:     "); k_putuint(VX_PHYS_PAGES); k_puts(" x 1KB, ");
    k_putuint(vx_phys_pages_free()); k_puts(" free\r\n");
    if (!swap_slots()) {
        k_puts("swap is off - SWAP <pages> reserves 1KB of disk per page\r\n");
        k_puts("(each page is 8 x 128B filesystem blocks; SWAP 0 gives it back)\r\n");
    }
}

static void cmd_pin(char *t[], u32 n)
{
    int pin;
    if (n < 2) { err("usage: PIN <n> [IN|OUT|UP|ON|OFF|PWM <v>]"); return; }
    pin = (int)ks_atou(t[1]);
    if (pin < 0 || pin >= port_gpio_pin_count()) { err("pin number out of range"); return; }
    if (n < 3) {
        k_puts("pin "); k_putint(pin); k_puts(" = ");
        k_putint(port_gpio_read(pin));
        k_crlf();
        return;
    }
    if (ks_ieq(t[2], "IN"))        { port_gpio_mode(pin, 0); k_puts("pin "); k_putint(pin); k_puts(" input\r\n"); }
    else if (ks_ieq(t[2], "OUT"))  { port_gpio_mode(pin, 1); k_puts("pin "); k_putint(pin); k_puts(" output\r\n"); }
    else if (ks_ieq(t[2], "UP"))   { port_gpio_mode(pin, 2); k_puts("pin "); k_putint(pin); k_puts(" input+pullup\r\n"); }
    else if (ks_ieq(t[2], "ON"))   { port_gpio_write(pin, 1); k_puts("pin "); k_putint(pin); k_puts(" high\r\n"); }
    else if (ks_ieq(t[2], "OFF"))  { port_gpio_write(pin, 0); k_puts("pin "); k_putint(pin); k_puts(" low\r\n"); }
    else if (ks_ieq(t[2], "PWM"))  {
        int v = (n > 3) ? (int)ks_atou(t[3]) : 128;
        port_gpio_analog_write(pin, v);
        k_puts("pin "); k_putint(pin); k_puts(" pwm "); k_putint(v); k_crlf();
    } else err("unknown PIN option (IN/OUT/UP/ON/OFF/PWM)");
}

/* ---------------------------- I2C / OLED / DHT --------------------------- */

/* Probe every 7-bit address on one bus and list who answers.  This is the
 * first thing to run when a module is wired up: an OLED is normally 0x3C. */
static void cmd_i2c(char *t[], u32 n)
{
    int bus = 0;
    u32 a;
    int found = 0;
    if (n > 1) bus = (int)ks_atou(t[1]);
    if (bus != 0 && bus != 1) { err("bus must be 0 (A4/A5) or 1 (Qwiic)"); return; }
    k_puts("scanning I2C bus "); k_putint(bus);
    k_puts(bus ? " (Qwiic, SDA 27, SCL 26)" : " (A4/A5, SDA 18, SCL 19)");
    k_crlf();
    for (a = 0x08; a < 0x78; a++) {
        if (port_i2c_probe(bus, (int)a) == 0) {
            k_puts("  device at 0x");
            k_puthex2(a);
            if (a == 0x3C || a == 0x3D) k_puts("  (SSD1306 OLED)");
            else if (a == 0x32) k_puts("  (SD2405 RTC)");
            else if (a == 0x3F) k_puts("  (HD44780 LCD backpack)");
            else if (a == 0x68 || a == 0x69) k_puts("  (DS1307/DS3231 RTC or MPU6050)");
            else if (a == 0x20 || a == 0x21 || a == 0x22) k_puts("  (PCF8574 expander)");
            else if (a == 0x76 || a == 0x77) k_puts("  (BMP280/BME280)");
            k_crlf();
            found++;
        }
    }
    if (!found) k_puts("  no device answered\r\n");
    else { k_putint(found); k_puts(" device(s)\r\n"); }
}

/* OLED: with no argument show the state, CLS clears, "<row> <text>" writes a
 * row (0..7), anything else scrolls a line onto the bottom row. */
static void cmd_oled(char *t[], u32 n)
{
    if (n < 2) {
        int rc = oled_init();
        if (rc == 0) {
            k_puts("SSD1306 128x64 at 0x"); k_puthex2((u32)oled_addr());
            k_puts(", 8 rows x 21 columns ready\r\n");
        } else {
            k_puts("no display found on I2C bus 0 (SDA 18 / SCL 19)\r\n");
        }
        return;
    }
    if (ks_ieq(t[1], "CLS")) {
        if (oled_init() != 0) { err("no OLED at 0x3C/0x3D"); return; }
        oled_clear();
        k_puts("display cleared\r\n");
        return;
    }
    if (oled_init() != 0) { err("no OLED at 0x3C/0x3D"); return; }

    if (t[1][0] >= '0' && t[1][0] <= '7' && t[1][1] == 0 && n > 2) {
        /* explicit row: OLED 3 hello there */
        char line[OLED_COLS + 1];
        u32 i, len = 0;
        for (i = 2; i < n && len < OLED_COLS; i++) {
            if (i > 2 && len < OLED_COLS) line[len++] = ' ';
            for (const char *p = t[i]; *p && len < OLED_COLS; p++) line[len++] = *p;
        }
        line[len] = 0;
        oled_text((int)(t[1][0] - '0'), line);
        k_puts("row "); k_putint((u32)(t[1][0] - '0'));
        k_puts(": "); k_puts(line); k_crlf();
        return;
    }

    /* scrolling text screen: shift every row up one and write the bottom */
    {
        static char prev[OLED_ROWS][OLED_COLS + 1];
        static int armed;
        char line[OLED_COLS + 1];
        u32 i, len = 0;
        int r;
        if (!armed) {
            for (r = 0; r < OLED_ROWS; r++) oled_row_text(r, prev[r], OLED_COLS + 1);
            armed = 1;
        }
        for (i = 1; i < n && len < OLED_COLS; i++) {
            if (i > 1 && len < OLED_COLS) line[len++] = ' ';
            for (const char *p = t[i]; *p && len < OLED_COLS; p++) line[len++] = *p;
        }
        line[len] = 0;
        for (r = 0; r < OLED_ROWS - 1; r++) {
            char tmp[OLED_COLS + 1];
            for (i = 0; i < OLED_COLS; i++) tmp[i] = prev[r + 1][i];
            tmp[OLED_COLS] = 0;
            for (i = 0; i < OLED_COLS; i++) prev[r][i] = tmp[i];
            oled_text(r, tmp);
        }
        for (i = 0; i < OLED_COLS; i++) prev[OLED_ROWS - 1][i] = (i < len) ? line[i] : ' ';
        oled_text(OLED_ROWS - 1, line);
        k_puts("oled: "); k_puts(line); k_crlf();
    }
}

static void cmd_dht(char *t[], u32 n)
{
    int pin = 7;                          /* the DHT22 on this board is on D7 */
    int temp10 = 0, hum10 = 0, rc;
    if (n > 1) pin = (int)ks_atou(t[1]);
    rc = dht_read(pin, &temp10, &hum10);
    if (rc != 0) {
        k_puts("DHT read failed (");
        if (rc == -1) k_puts("no answer from the sensor");
        else if (rc == -2) k_puts("40 bits did not arrive");
        else if (rc == -10) k_puts("checksum mismatch");
        else if (rc == -11) k_puts("implausible value");
        else k_puts("error");
        k_puts(") - check pin "); k_putint(pin);
        k_puts(" and the pull-up\r\n");
        return;
    }
    k_puts("DHT22 pin "); k_putint(pin); k_puts(": ");
    k_putint(temp10 / 10); k_puts(".");
    { int d = temp10 % 10; if (d < 0) d = -d; k_putint(d); }
    k_puts(" C, ");
    k_putint(hum10 / 10); k_puts(".");
    k_putint(hum10 % 10);
    k_puts(" %RH\r\n");
}

/* ------------------------------------------------------------- RTC ------- */
/* read exactly w decimal digits, -1 when they are not there */
static int rtc_rdn(const char *p, int w, int *out)
{
    int v = 0, i;
    for (i = 0; i < w; i++) {
        if (p[i] < '0' || p[i] > '9') return -1;
        v = v * 10 + (p[i] - '0');
    }
    *out = v;
    return 0;
}

static void cmd_rtc(char *t[], u32 n)
{
    struct vx_clock c;
    char buf[24];

    if (n >= 2 && ks_ieq(t[1], "SET")) {
        char s[28];
        u32 i, k = 0;
        int y4, mo, d, h, mi, sec, rc;
        if (n < 3) { err("usage: RTC SET YYYY-MM-DD HH:MM:SS"); return; }
        for (i = 2; i < n && k < (u32)sizeof(s) - 2; i++) {
            if (k) s[k++] = ' ';
            for (const char *q = t[i]; *q && k < (u32)sizeof(s) - 2; q++) s[k++] = *q;
        }
        s[k] = 0;
        if (k < 19 || s[4] != '-' || s[7] != '-' || (s[10] != ' ' && s[10] != 'T') ||
            s[13] != ':' || s[16] != ':' ||
            rtc_rdn(s + 0, 4, &y4) != 0 || rtc_rdn(s + 5, 2, &mo) != 0 ||
            rtc_rdn(s + 8, 2, &d) != 0 || rtc_rdn(s + 11, 2, &h) != 0 ||
            rtc_rdn(s + 14, 2, &mi) != 0 || rtc_rdn(s + 17, 2, &sec) != 0) {
            err("usage: RTC SET YYYY-MM-DD HH:MM:SS");
            return;
        }
        if (y4 < 2000 || y4 > 2099 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
            h > 23 || mi > 59 || sec > 59) {
            err("that is not a date the clock can hold (2000-2099)");
            return;
        }
        c.year = (u8)(y4 - 2000);
        c.month = (u8)mo;
        c.day = (u8)d;
        c.hour = (u8)h;
        c.minute = (u8)mi;
        c.second = (u8)sec;
        c.week = (u8)rtc_day_of_week(y4, mo, d);
        rc = rtc_write(&c);
        if (rc != 0) { err("RTC did not accept the time (no answer at 0x32)"); return; }
        rtc_format(&c, buf, (int)sizeof(buf));
        if (rtc_read(&c) == 0 && rtc_valid(&c)) {      /* read it back */
            rtc_format(&c, buf, (int)sizeof(buf));
            k_puts("RTC set: "); k_puts(buf); k_crlf();
        } else {
            k_puts("RTC set, but the read-back looks wrong (check the backup cell)\r\n");
        }
        return;
    }

    if (!rtc_present()) {
        k_puts("no RTC answered at I2C 0x32 (SD2405 wants SDA 18 / SCL 19)\r\n");
        return;
    }
    if (rtc_read(&c) != 0) { err("RTC 0x32 did not answer the read"); return; }
    rtc_format(&c, buf, (int)sizeof(buf));
    k_puts("RTC SD2405AL at 0x32: "); k_puts(buf);
    if (rtc_valid(&c)) {
        static const char *const wd[7] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        k_puts("  ");
        k_puts(wd[c.week % 7]);
    } else {
        k_puts("  (calendar never set - RTC SET YYYY-MM-DD HH:MM:SS)");
    }
    k_crlf();
}

/* list what a module exports, so BUILD/INSTALL answers "what can I call?" */
static void show_exports(const char *name)
{
    struct vx_module *m = ext_find(name);
    u32 k;
    if (!m) return;
    k_puts("  exports: ");
    for (k = 0; k < m->nfunc; k++) {
        if (k) k_puts(", ");
        k_puts(m->func[k].name);
    }
    k_crlf();
}

static void cmd_ext(char *t[], u32 n)
{
    if (n < 2 || ks_ieq(t[1], "LIST")) {
        u32 i, k;
        k_puts("installed extension libraries:\r\n");
        for (i = 0; i < VX_MAX_MOD; i++) {
            struct vx_module *m = ext_at(i);
            if (!m || !m->used) continue;
            k_puts("  "); k_puts(m->name);
            k_puts("  (pid "); k_putuint((u32)m->pid); k_puts(")  exports: ");
            for (k = 0; k < m->nfunc; k++) {
                if (k) k_puts(", ");
                k_puts(m->func[k].name);
            }
            k_crlf();
        }
        k_puts("  "); k_putuint(ext_count()); k_puts(" module(s)\r\n");
        return;
    }
    if (ks_ieq(t[1], "BUILD") && n >= 3) {
        int len = load_source(t[2]);
        char mod[12];
        if (len < 0) return;
        {
            const char *base = t[2], *p = t[2];
            u32 i = 0;
            while (*p) { if (*p == '\\' || *p == '/') base = p + 1; p++; }
            while (base[i] && base[i] != '.' && i + 1 < sizeof(mod)) { mod[i] = base[i]; i++; }
            mod[i] = 0;
        }
        if (n >= 4) ks_copy(mod, t[3], sizeof(mod));
        if (ext_build(mod, g_src, (u32)len) != 0) {
            err(ext_error());
            return;
        }
        k_puts("extension installed: ");
        k_puts(mod);
        k_crlf();
        show_exports(mod);
        return;
    }
    if (ks_ieq(t[1], "INSTALL") && n >= 3) {
        if (ext_install_file(t[2], (n >= 4) ? t[3] : 0) != 0) {
            err(ext_error());
            return;
        }
        k_puts("extension installed: ");
        k_puts((n >= 4) ? t[3] : t[2]);
        k_crlf();
        show_exports((n >= 4) ? t[3] : t[2]);
        return;
    }
    if (ks_ieq(t[1], "DEL") && n >= 3) {
        if (ext_uninstall(t[2]) != 0) { err(ext_error()); return; }
        k_puts("extension unloaded: "); k_puts(t[2]); k_crlf();
        return;
    }
    err("usage: EXT [LIST|BUILD <f.c> [name]|INSTALL <f.ext> [name]|DEL <name>]");
}

static void cmd_api(void)
{
    u32 i;
    k_puts("native library (call these from C with an `extern` declaration):\r\n");
    for (i = 0; i < VX_MAX_NAT; i++) {
        const struct vx_native *nn = vx_native_at(i);
        if (!nn || nn->kind == NAT_FREE) continue;
        k_puts("  ");
        k_puts(nn->name);
        if (nn->kind == NAT_MODULE) k_puts("   [extension]");
        k_crlf();
    }
}

static void cmd_time(void)
{
    u32 ms = port_time_ms();
    k_puts("uptime ");
    k_putuint(ms / 1000u);
    k_puts(".");
    k_putpad((i32)((ms % 1000u) / 100u), 1);
    k_puts("s  (");
    k_putuint(ms);
    k_puts(" ms)\r\n");
}

/* ------------------------------------------------------------- dispatcher --- */
void sh_line(const char *line)
{
    char buf[96];
    char *t[8];
    u32 n;

    if (g_paste[0]) { paste_line(line); return; }

    ks_copy(buf, line, sizeof(buf));
    n = split_args(buf, t, 8);
    if (n == 0) return;

    {
        const char *c1 = (n > 1) ? t[1] : 0;
        const char *cmd = t[0];

        if (ks_ieq(cmd, "HELP") || ks_ieq(cmd, "?")) { cmd_help(); return; }
        if (ks_ieq(cmd, "CLS"))     { k_puts("\x1b[2J\x1b[H"); return; }
        if (ks_ieq(cmd, "VER")) {
            k_puts(VX_BANNER); k_crlf();
            k_puts("built " __DATE__ " " __TIME__ "\r\n");
            k_puts("target: Arduino UNO R4 WiFi (RA4M1, Cortex-M4F)  port: ");
#ifdef VX_PORT_NAME
            k_puts(VX_PORT_NAME);
#else
            k_puts("unknown");
#endif
            k_crlf();
            return;
        }
        if (ks_ieq(cmd, "DIR"))     { cmd_dir(c1); return; }
        if (ks_ieq(cmd, "CD"))      { cmd_cd(c1); return; }
        if (ks_ieq(cmd, "MD") || ks_ieq(cmd, "MKDIR")) {
            if (!c1) { err("usage: MD <dir>"); return; }
            join_path(c1, g_path, sizeof(g_path));
            if (fs_mkdir(g_path) != 0) err("cannot create directory");
            else { k_puts("created "); k_puts(g_path); k_crlf(); }
            return;
        }
        if (ks_ieq(cmd, "RD") || ks_ieq(cmd, "RMDIR")) {
            if (!c1) { err("usage: RD <dir>"); return; }
            join_path(c1, g_path, sizeof(g_path));
            if (fs_rmdir(g_path) != 0) err("cannot remove directory");
            return;
        }
        if (ks_ieq(cmd, "TYPE")) {
            if (!c1) { err("usage: TYPE <file>"); return; }
            cmd_type(c1);
            return;
        }
        if (ks_ieq(cmd, "DEL") || ks_ieq(cmd, "ERASE")) {
            if (!c1) { err("usage: DEL <file>"); return; }
            join_path(c1, g_path, sizeof(g_path));
            if (fs_delete(g_path) != 0) err("cannot delete file");
            return;
        }
        if (ks_ieq(cmd, "COPY")) {
            if (n < 3) { err("usage: COPY <from> <to>   (COPY CON <file> types one in)"); return; }
            if (ks_ieq(t[1], "CON")) {
                join_path(t[2], g_path, sizeof(g_path));
                fs_delete(g_path);                    /* COPY CON overwrites */
                ks_copy(g_paste, g_path, sizeof(g_paste));
                k_puts("type the file, finish with a single . on its own line\r\n");
                return;
            }
            join_path(t[1], g_path, sizeof(g_path));
            {
                char dst[40];
                join_path(t[2], dst, sizeof(dst));
                if (fs_copy(g_path, dst) != 0) err("copy failed");
                else { k_puts("copied to "); k_puts(dst); k_crlf(); }
            }
            return;
        }
        if (ks_ieq(cmd, "REN") || ks_ieq(cmd, "RENAME")) {
            if (n < 3) { err("usage: REN <from> <to>"); return; }
            join_path(t[1], g_path, sizeof(g_path));
            {
                char dst[40];
                join_path(t[2], dst, sizeof(dst));
                if (fs_rename(g_path, dst) != 0) err("rename failed");
            }
            return;
        }
        if (ks_ieq(cmd, "ECHO")) {
            u32 i;
            for (i = 1; i < n; i++) {
                if (i > 1) k_putc(' ');
                k_puts(t[i]);
            }
            k_crlf();
            return;
        }
        if (ks_ieq(cmd, "CC")) { cmd_cc(c1, (n > 2) ? t[2] : 0); return; }
        if (ks_ieq(cmd, "RUN")) { cmd_run(c1, 1); return; }
        if (ks_ieq(cmd, "START")) { cmd_run(c1, 0); return; }
        if (ks_ieq(cmd, "PS")) { cmd_ps(); return; }
        if (ks_ieq(cmd, "KILL")) {
            if (!c1) { err("usage: KILL <pid>"); return; }
            sched_kill((int)ks_atou(c1));
            return;
        }
        if (ks_ieq(cmd, "MEM")) { cmd_mem(); return; }
    if (ks_ieq(cmd, "SWAP")) { cmd_swap(t, n); return; }
        if (ks_ieq(cmd, "PIN")) { cmd_pin(t, n); return; }
        if (ks_ieq(cmd, "PINS")) {
            k_puts("pins available: "); k_putint(port_gpio_pin_count()); k_crlf();
            return;
        }
        if (ks_ieq(cmd, "I2C")) { cmd_i2c(t, n); return; }
        if (ks_ieq(cmd, "OLED")) { cmd_oled(t, n); return; }
        if (ks_ieq(cmd, "DHT")) { cmd_dht(t, n); return; }
        if (ks_ieq(cmd, "RTC")) { cmd_rtc(t, n); return; }
        if (ks_ieq(cmd, "AR")) {
            if (!c1) { err("usage: AR <pin>"); return; }
            k_puts("A"); k_putint((int)ks_atou(c1)); k_puts(" = ");
            k_putint(port_gpio_analog_read((int)ks_atou(c1)));
            k_crlf();
            return;
        }
        if (ks_ieq(cmd, "AW")) {
            if (n < 3) { err("usage: AW <pin> <0..255>"); return; }
            port_gpio_analog_write((int)ks_atou(c1), (int)ks_atou(t[2]));
            return;
        }
        if (ks_ieq(cmd, "TONE")) {
            if (n < 3) { err("usage: TONE <pin> <hz> [ms]"); return; }
            port_gpio_tone((int)ks_atou(c1), (int)ks_atou(t[2]),
                           (n > 3) ? (int)ks_atou(t[3]) : 200);
            return;
        }
        if (ks_ieq(cmd, "PUT") || ks_ieq(cmd, "UPLOAD")) {
            if (!c1) { err("usage: PUT <file>"); return; }
            join_path(c1, g_path, sizeof(g_path));
            xfer_put(g_path);
            return;
        }
        if (ks_ieq(cmd, "GET") || ks_ieq(cmd, "DOWNLOAD")) {
            u8 fidx;
            if (!c1) { err("usage: GET <file>"); return; }
            join_path(c1, g_path, sizeof(g_path));
            if (fs_resolve(g_path, &fidx) != 0 || fs_is_dir(fidx)) {
                err2("file not found: ", c1);
                return;
            }
            xfer_get(g_path);
            return;
        }
        if (ks_ieq(cmd, "EXT")) { cmd_ext(t, n); return; }
        if (ks_ieq(cmd, "API")) { cmd_api(); return; }
        if (ks_ieq(cmd, "TIME")) { cmd_time(); return; }
        if (ks_ieq(cmd, "SLEEP")) {
            u32 ms = ks_atou(c1);
            u32 t0 = port_time_ms();
            while ((u32)(port_time_ms() - t0) < ms) port_idle();
            return;
        }
        if (ks_ieq(cmd, "FORMAT")) {
            if (ks_ieq(c1, "YES")) {
                fs_format();
                k_puts("filesystem formatted\r\n");
            } else {
                k_puts("this erases everything - type: FORMAT YES\r\n");
            }
            return;
        }
        if (ks_ieq(cmd, "REBOOT")) {
            port_halt("reboot requested");
            return;
        }
        err2("unknown command: ", cmd);
        k_puts("type HELP\r\n");
    }
}

/* ------------------------------------------------------------- watchdogs --- */
void sh_poll(void)
{
    if (!g_busy) return;
    {
        struct vx_proc *p = sched_get(g_fg_pid);
        if (!p || p->state == PS_ZOMBIE || p->state == PS_FREE) {
            g_busy = 0;
            g_fg_pid = -1;
            if (!g_quiet) sh_prompt();
        }
    }
}
