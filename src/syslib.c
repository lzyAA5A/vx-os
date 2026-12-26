/* syslib.c - the native library and the SYS instruction dispatcher.
 *
 * Every VM instruction executes inside the page table of its task; a native
 * is the only door out of the sandbox, and it validates every pointer it is
 * handed (vx_virt_* returns a fault instead of dereferencing), so a task
 * cannot use the API to reach memory it does not own.
 */
#include "vx_syslib.h"
#include "vx_sched.h"
#include "vx_fs.h"
#include "vx_kern.h"
#include "vx_dev.h"

static struct vx_native g_nat[VX_MAX_NAT];

/* ------------------------------------------------------------- registry --- */
int vx_native_id(const char *name)
{
    u32 i;
    for (i = 0; i < VX_MAX_NAT; i++)
        if (g_nat[i].kind && ks_ieq(g_nat[i].name, name)) return (int)i;
    return -1;
}

const char *vx_native_name(u32 id)
{
    return (id < VX_MAX_NAT && g_nat[id].kind) ? g_nat[id].name : "";
}

const struct vx_native *vx_native_at(u32 id)
{
    return (id < VX_MAX_NAT && g_nat[id].kind) ? &g_nat[id] : 0;
}

static int native_slot(const char *name, u8 arity, u8 kind)
{
    u32 i;
    if (vx_native_id(name) >= 0) return -1;              /* duplicate */
    for (i = 1; i < VX_MAX_NAT; i++) {                   /* 0 = con_putc, keep */
        if (!g_nat[i].kind) {
            g_nat[i].kind = kind;
            g_nat[i].arity = arity;
            g_nat[i].name = name;
            return (int)i;
        }
    }
    return -1;
}

int vx_native_add(const char *name, u8 arity, vx_native_fn fn)
{
    int i = native_slot(name, arity, NAT_C);
    if (i < 0) return -1;
    g_nat[i].fn = fn;
    return i;
}

int vx_native_add_module(const char *name, u8 arity, u8 mod, u16 entry)
{
    int i = native_slot(name, arity, NAT_MODULE);
    if (i < 0) return -1;
    g_nat[i].mod = mod;
    g_nat[i].entry = entry;
    return i;
}

void vx_native_remove_module(u8 mod)
{
    u32 i;
    for (i = 0; i < VX_MAX_NAT; i++)
        if (g_nat[i].kind == NAT_MODULE && g_nat[i].mod == mod) {
            g_nat[i].kind = NAT_FREE;
            g_nat[i].name = 0;
        }
}

/* ------------------------------------------------------- vm memory access -- */
/* Copy a NUL terminated string out of the task's address space. */
int vx_vm_str(struct vx_vm *vm, u32 va, char *dst, u32 maxlen)
{
    struct vx_proc *p = vx_current_proc();
    u32 i = 0;
    if (!p) return -1;
    while (i + 1 < maxlen) {
        if (vx_virt_read(&p->mmu, va + i, &dst[i], 1) != 0) {
            dst[i] = 0;
            vm->trap_addr = va + i;
            vm->fault = VX_F_BADPTR;
            return -1;
        }
        if (dst[i] == 0) return (int)i;
        i++;
    }
    dst[i] = 0;
    return (int)i;
}

static u8 bad_ptr(struct vx_vm *vm, u32 va)
{
    vm->trap_addr = va;
    vm->fault = VX_F_BADPTR;
    return VX_R_TRAP;
}

/* ============================ natives ==================================== */
static u8 n_con_putc(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    k_putc((char)(a1 & 0xFF));
    *ret = a1 & 0xFF;
    return VX_R_QUANTUM;
}

static u8 n_con_write(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    char buf[40];
    u32 done = 0;
    (void)a2; (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    /* stream in chunks so a long string still costs only 40 bytes of stack */
    for (;;) {
        u32 i = 0;
        int end = 0;
        while (i + 1 < sizeof(buf)) {
            char c;
            if (vx_virt_read(&p->mmu, a1 + done + i, &c, 1) != 0)
                return bad_ptr(vm, a1 + done + i);
            if (c == 0) { end = 1; break; }
            buf[i++] = c;
        }
        buf[i] = 0;
        k_puts(buf);
        done += i;
        if (end) break;
    }
    *ret = done;
    return VX_R_QUANTUM;
}

static u8 n_con_writeint(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    k_putint((i32)a1);
    *ret = a1;
    return VX_R_QUANTUM;
}

static u8 n_con_writehex(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    k_puthex(a1);
    *ret = a1;
    return VX_R_QUANTUM;
}

static u8 n_con_writeln(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    k_crlf();
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_con_getc(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)a1; (void)a2; (void)a3; (void)a4;
    {
        /* grab the line from the shell buffer if one is waiting */
        int c = port_console_getc();
        if (c < 0) *ret = 0xFFFFFFFFu;      /* -1 : no input */
        else { *ret = (u32)c; }
    }
    (void)vm;
    return VX_R_QUANTUM;
}

static u8 n_time_ms(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = port_time_ms();
    return VX_R_QUANTUM;
}

static u8 n_sleep_ms(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    (void)vm; (void)a2; (void)a3; (void)a4;
    if (p) p->wake = port_time_ms() + a1;
    *ret = 0;
    return VX_R_SLEEP;
}

static u8 n_exit(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    (void)vm; (void)a2; (void)a3; (void)a4;
    if (p) p->exit_code = (u8)a1;
    *ret = 0;
    return VX_R_SYSEXIT;
}

static u8 n_yield(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = 0;
    return VX_R_YIELD;
}

static u8 n_pid(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = p ? p->pid : 0;
    return VX_R_QUANTUM;
}

/* ------------------------------- GPIO ------------------------------------ */
static u8 n_gpio_mode(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a3; (void)a4;
    port_gpio_mode((int)a1, (int)a2);
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_gpio_write(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a3; (void)a4;
    port_gpio_write((int)a1, (int)a2);
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_gpio_read(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    *ret = (u32)port_gpio_read((int)a1) & 1u;
    return VX_R_QUANTUM;
}

static u8 n_gpio_aread(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    *ret = (u32)port_gpio_analog_read((int)a1);
    return VX_R_QUANTUM;
}

static u8 n_gpio_awrite(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a3; (void)a4;
    port_gpio_analog_write((int)a1, (int)a2);
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_gpio_tone(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a4;
    port_gpio_tone((int)a1, (int)a2, (int)a3);
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_gpio_count(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = (u32)port_gpio_pin_count();
    return VX_R_QUANTUM;
}

/* --------------------------- OLED + DHT22 -------------------------------- */
/* The OLED is 8 rows of 21 characters.  oled_text(row, "HI") paints a row and
 * flushes just that page over I2C.  The temperature and humidity come back in
 * tenths (175 = 17.5 C), matching the shell's DHT command; both share one
 * sensor sample so a program that reads the pair gets a matching pair. */
static u8 n_oled_text(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    char buf[OLED_COLS + 1];
    int row = (int)a1;
    (void)a3; (void)a4;
    if (vx_vm_str(vm, a2, buf, (int)sizeof(buf)) < 0) { *ret = (u32)-1; return VX_R_QUANTUM; }
    *ret = (u32)(int32_t)oled_text(row, buf);
    return VX_R_QUANTUM;
}

static u8 n_oled_clear(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    oled_clear();
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_oled_rows(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = (u32)((int32_t)OLED_ROWS | ((int32_t)OLED_COLS << 8));
    return VX_R_QUANTUM;
}

static u8 n_dht_temp(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    *ret = (u32)(int32_t)dht_temp((int)a1);
    return VX_R_QUANTUM;
}

static u8 n_dht_hum(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    *ret = (u32)(int32_t)dht_hum((int)a1);
    return VX_R_QUANTUM;
}

/* rtc_now(dst) - write "YYYY-MM-DD HH:MM:SS" into the caller's buffer.
 * 0 = written, -1 = no clock at 0x32, -2 = the clock's calendar was never
 * set (year 0xFF), which is what a fresh SD2405 reports. */
static u8 n_rtc_now(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    struct vx_clock c;
    char s[24];
    u32 i;
    (void)a2; (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    if (!rtc_present()) { *ret = (u32)(int32_t)-1; return VX_R_QUANTUM; }
    if (rtc_read(&c) != 0) { *ret = (u32)(int32_t)-1; return VX_R_QUANTUM; }
    if (!rtc_valid(&c)) { *ret = (u32)(int32_t)-2; return VX_R_QUANTUM; }
    rtc_format(&c, s, (int)sizeof(s));
    for (i = 0; i < 20; i++) {
        char ch = s[i];
        if (vx_virt_write(&p->mmu, a1 + i, &ch, 1) != 0) return bad_ptr(vm, a1 + i);
        if (!ch) break;
    }
    *ret = 0;
    return VX_R_QUANTUM;
}

/* ------------------------------ memory ----------------------------------- */
static u8 n_mem_alloc(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    u32 need = (a1 + 3u) & ~3u;
    u32 base, first, last, i;
    (void)vm; (void)a2; (void)a3; (void)a4;
    if (!p || need == 0) { *ret = 0; return VX_R_QUANTUM; }
    if (p->heap_top + need > VX_HEAP_END) { *ret = 0; return VX_R_QUANTUM; }

    base  = p->heap_top;
    first = base >> VX_PAGE_SHIFT;
    last  = (base + need - 1) >> VX_PAGE_SHIFT;
    /* pages are mapped lazily: the task only pays for what it touches */
    for (i = first; i <= last; i++) {
        if (!p->mmu.pte[i]) {
            if (vx_page_map(&p->mmu, i, PTE_R | PTE_W) != 0) {
                *ret = 0;                    /* out of physical pages */
                return VX_R_QUANTUM;
            }
        }
    }
    p->heap_top = base + need;
    *ret = base;
    return VX_R_QUANTUM;
}

static u8 n_mem_free_pages(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    *ret = vx_phys_pages_free();
    return VX_R_QUANTUM;
}

/* ----------------------------- filesystem -------------------------------- */
static u8 n_fs_size(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    char name[VX_NAME_LEN + 40];
    (void)a2; (void)a3; (void)a4;
    if (vx_vm_str(vm, a1, name, sizeof(name)) < 0) return VX_R_TRAP;
    *ret = fs_file_size(name);
    return VX_R_QUANTUM;
}

static u8 n_fs_read(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    char name[VX_NAME_LEN + 40];
    u8 chunk[32];
    u32 done = 0;
    (void)a4;
    if (!p) return VX_R_TRAP;
    if (vx_vm_str(vm, a1, name, sizeof(name)) < 0) return VX_R_TRAP;
    while (done < a3) {
        u32 want = a3 - done;
        int got;
        if (want > sizeof(chunk)) want = sizeof(chunk);
        got = fs_read_part(name, done, chunk, want);
        if (got <= 0) break;
        if (vx_virt_write(&p->mmu, a2 + done, chunk, (u32)got) != 0)
            return bad_ptr(vm, a2 + done);
        done += (u32)got;
    }
    *ret = done;
    return VX_R_QUANTUM;
}

static u8 n_fs_write(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    char name[VX_NAME_LEN + 40];
    static u8 stage[VX_BLOCK * 2];       /* 512 B: keeps SRAM free for pages  */
    (void)a4;
    if (!p) return VX_R_TRAP;
    if (vx_vm_str(vm, a1, name, sizeof(name)) < 0) return VX_R_TRAP;
    if (a3 > sizeof(stage)) a3 = sizeof(stage);
    if (a3 && vx_virt_read(&p->mmu, a2, stage, a3) != 0)
        return bad_ptr(vm, a2);
    *ret = (fs_write_file(name, stage, a3) == 0) ? 0u : 0xFFFFFFFFu;
    return VX_R_QUANTUM;
}

static u8 n_fs_del(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    char name[VX_NAME_LEN + 40];
    (void)a2; (void)a3; (void)a4;
    if (vx_vm_str(vm, a1, name, sizeof(name)) < 0) return VX_R_TRAP;
    *ret = (fs_delete(name) == 0) ? 0u : 0xFFFFFFFFu;
    return VX_R_QUANTUM;
}

/* ------------------------------- strings --------------------------------- */
static u8 n_str_len(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    u32 n = 0;
    (void)a2; (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    for (;;) {
        char c;
        if (vx_virt_read(&p->mmu, a1 + n, &c, 1) != 0) return bad_ptr(vm, a1 + n);
        if (!c) break;
        if (++n > 4096) break;
    }
    *ret = n;
    return VX_R_QUANTUM;
}

static u8 n_str_cmp(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    u32 i = 0;
    (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    for (;;) {
        char c1, c2;
        if (vx_virt_read(&p->mmu, a1 + i, &c1, 1) != 0) return bad_ptr(vm, a1 + i);
        if (vx_virt_read(&p->mmu, a2 + i, &c2, 1) != 0) return bad_ptr(vm, a2 + i);
        if (c1 != c2) { *ret = (u32)((i32)(u8)c1 - (i32)(u8)c2); return VX_R_QUANTUM; }
        if (!c1) break;
        i++;
    }
    *ret = 0;
    return VX_R_QUANTUM;
}

static u8 n_str_copy(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    u32 i = 0;
    (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    for (;;) {
        char c;
        if (vx_virt_read(&p->mmu, a2 + i, &c, 1) != 0) return bad_ptr(vm, a2 + i);
        if (vx_virt_write(&p->mmu, a1 + i, &c, 1) != 0) return bad_ptr(vm, a1 + i);
        i++;
        if (!c) break;
        if (i > 4096) break;
    }
    *ret = i - 1;
    return VX_R_QUANTUM;
}

static u8 n_str_cat(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    struct vx_proc *p = vx_current_proc();
    u32 i = 0, j = 0;
    (void)a3; (void)a4;
    if (!p) return VX_R_TRAP;
    for (;;) {                                  /* find the end of dst */
        char c;
        if (vx_virt_read(&p->mmu, a1 + i, &c, 1) != 0) return bad_ptr(vm, a1 + i);
        if (!c) break;
        if (++i > 4096) { *ret = i; return VX_R_QUANTUM; }
    }
    for (;;) {                                  /* append src */
        char c;
        if (vx_virt_read(&p->mmu, a2 + j, &c, 1) != 0) return bad_ptr(vm, a2 + j);
        if (vx_virt_write(&p->mmu, a1 + i + j, &c, 1) != 0) return bad_ptr(vm, a1 + i + j);
        j++;
        if (!c) break;
        if (j > 4096) break;
    }
    *ret = i + j - 1;
    return VX_R_QUANTUM;
}

/* ------------------------------ misc ------------------------------------- */
static u32 g_rnd = 0x1234567u;
static u8 n_rand(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a1; (void)a2; (void)a3; (void)a4;
    g_rnd = g_rnd * 1103515245u + 12345u;
    *ret = (g_rnd >> 16) & 0x7FFF;
    return VX_R_QUANTUM;
}

static u8 n_ext_has(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    char name[40];
    (void)a2; (void)a3; (void)a4;
    if (vx_vm_str(vm, a1, name, sizeof(name)) < 0) return VX_R_TRAP;
    *ret = (vx_native_id(name) >= 0) ? 1u : 0u;
    return VX_R_QUANTUM;
}

static u8 n_kill(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret)
{
    (void)vm; (void)a2; (void)a3; (void)a4;
    sched_kill((int)a1);
    *ret = 0;
    return VX_R_QUANTUM;
}

/* ------------------------------------------------------------ the table --- */
static const struct { const char *name; u8 arity; vx_native_fn fn; } g_builtin[] = {
    { "con_putc",        1, n_con_putc        },
    { "con_write",       1, n_con_write       },
    { "con_writeint",    1, n_con_writeint    },
    { "con_writehex",    1, n_con_writehex    },
    { "con_writeln",     0, n_con_writeln     },
    { "con_getc",        0, n_con_getc        },
    { "time_ms",         0, n_time_ms         },
    { "sleep_ms",        1, n_sleep_ms        },
    { "exit",            1, n_exit            },
    { "yield",           0, n_yield           },
    { "pid",             0, n_pid             },
    { "gpio_mode",       2, n_gpio_mode       },
    { "gpio_write",      2, n_gpio_write      },
    { "gpio_read",       1, n_gpio_read       },
    { "gpio_analog_read",1, n_gpio_aread      },
    { "gpio_analog_write",2,n_gpio_awrite     },
    { "gpio_tone",       3, n_gpio_tone       },
    { "gpio_count",      0, n_gpio_count      },
    { "oled_text",       2, n_oled_text       },
    { "oled_clear",      0, n_oled_clear      },
    { "oled_rows",       0, n_oled_rows       },
    { "dht_temp",        1, n_dht_temp        },
    { "dht_hum",         1, n_dht_hum         },
    { "rtc_now",         1, n_rtc_now         },
    { "mem_alloc",       1, n_mem_alloc       },
    { "mem_free_pages",  0, n_mem_free_pages  },
    { "fs_size",         1, n_fs_size         },
    { "fs_read",         3, n_fs_read         },
    { "fs_write",        3, n_fs_write        },
    { "fs_del",          1, n_fs_del          },
    { "str_len",         1, n_str_len         },
    { "str_cmp",         2, n_str_cmp         },
    { "str_copy",        2, n_str_copy        },
    { "str_cat",         2, n_str_cat         },
    { "ext_has",         1, n_ext_has         },
    { "rand",            0, n_rand            },
    { "kill",            1, n_kill            },
};

void vx_syslib_init(void)
{
    u32 i;
    for (i = 0; i < VX_MAX_NAT; i++) { g_nat[i].kind = NAT_FREE; g_nat[i].name = 0; }
    /* slot 0 is reserved so that an all-zero SYS immediate is never valid */
    for (i = 0; i < VX_ARRAY_LEN(g_builtin); i++)
        vx_native_add(g_builtin[i].name, g_builtin[i].arity, g_builtin[i].fn);
    g_rnd ^= port_time_ms();
}

/* ------------------------------------------------------------- dispatch --- */
u8 vx_syscall(struct vx_vm *vm, u32 id)
{
    const struct vx_native *n = vx_native_at(id);
    u32 ret = 0;
    u8  r;

    if (!n) {
        vm->fault = VX_F_BADOP;
        vm->trap_addr = id;
        return VX_R_TRAP;
    }
    if (n->kind == NAT_C) {
        r = n->fn(vm, vm->reg[1], vm->reg[2], vm->reg[3], vm->reg[4], &ret);
    } else {
        extern u8 vx_module_call(struct vx_vm *vm, u8 mod, u16 entry, u8 nargs, u32 *ret);
        r = vx_module_call(vm, n->mod, n->entry, n->arity, &ret);
    }
    vm->reg[0] = ret;
    if (r == VX_R_TRAP && vm->fault == VX_F_NONE) vm->fault = VX_F_BADOP;
    return r;
}
