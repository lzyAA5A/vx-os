/* sched.c - image loader, task control blocks and the round-robin scheduler.
 *
 * The kernel is single threaded: one loop runs a slice of the current task's
 * VM, then returns to the shell.  Preemption is therefore trivially safe -
 * the switch point is a plain C return, and the whole VM context (16
 * registers + pc + flags) is swapped inside the interpreter.  There is no
 * assembly context switch and no shared stack to corrupt.
 */
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_fs.h"
#include "vx_kern.h"

static struct vx_proc  g_proc[VX_MAX_PROC];
static struct vx_proc *g_run;        /* task whose VM is executing now   */
static int  g_cur = -1;              /* slot index of the running task   */
static u32  g_rr;                    /* round-robin cursor               */
static u32  g_ticks;

/* ===================== image parsing ===================== */
u32 vx_img_offset_code(void) { return IH_WORDS * 4u; }
u32 vx_img_offset_ro(const struct vx_img *im) { return vx_img_offset_code() + im->code_words * 4u; }
u32 vx_img_offset_data(const struct vx_img *im) { return vx_img_offset_ro(im) + IMG_PAD4(im->ro_len); }
u32 vx_img_offset_syms(const struct vx_img *im) { return vx_img_offset_data(im) + IMG_PAD4(im->data_len); }
u32 vx_img_offset_patch(const struct vx_img *im) { return vx_img_offset_syms(im) + im->nsyms * VX_SYM_LEN; }
u32 vx_img_offset_exports(const struct vx_img *im) { return vx_img_offset_patch(im) + im->npatch * 8u; }
u32 vx_img_total(const struct vx_img *im) { return vx_img_offset_exports(im) + im->nexports * (VX_SYM_LEN + 4u); }

int vx_img_parse(const void *blob, u32 len, struct vx_img *im)
{
    const u32 *h = (const u32 *)blob;
    const u8  *b = (const u8 *)blob;

    if (!blob || len < IH_WORDS * 4u) return -1;
    if (h[IH_MAGIC] != VX_IMG_MAGIC)  return -2;
    if (h[IH_VERSION] != VX_IMG_VERSION) return -3;

    im->hdr        = h;
    im->entry      = h[IH_ENTRY];
    im->code_words = h[IH_CODE_WORDS];
    im->ro_len     = h[IH_RO_LEN];
    im->data_len   = h[IH_DATA_LEN];
    im->bss_len    = h[IH_BSS_LEN];
    im->stack_len  = h[IH_STACK_LEN];
    im->nsyms      = h[IH_NSYMS];
    im->npatch     = h[IH_NPATCH];
    im->nexports   = h[IH_NEXPORTS];

    if (im->code_words == 0 || im->code_words > VX_CODE_PAGES * (VX_PAGE_SIZE / 4)) return -4;
    if (im->nsyms > 255 || im->npatch > 255 || im->nexports > 32) return -5;
    if (im->data_len + im->bss_len > VX_DATA_PAGES * VX_PAGE_SIZE) return -6;
    if (im->ro_len > VX_RO_PAGES * VX_PAGE_SIZE) return -7;
    if (im->entry >= im->code_words) return -8;

    im->total_bytes = vx_img_total(im);
    if (im->total_bytes > len) return -9;

    im->code    = h + IH_WORDS;
    im->ro      = b + vx_img_offset_ro(im);
    im->data    = b + vx_img_offset_data(im);
    im->syms    = (const char *)(b + vx_img_offset_syms(im));
    im->patch   = (const u32 *)(b + vx_img_offset_patch(im));
    im->exports = (const char *)(b + vx_img_offset_exports(im));
    return 0;
}

/* ===================== task slots ===================== */
struct vx_proc *vx_cur_get(void) { return g_run; }

struct vx_proc *vx_cur_set(struct vx_proc *p)
{
    struct vx_proc *old = g_run;
    g_run = p;
    return old;
}

struct vx_proc *vx_current_proc(void) { return g_run; }

struct vx_proc *sched_slot(u32 i) { return (i < VX_MAX_PROC) ? &g_proc[i] : 0; }

struct vx_proc *sched_current(void) { return (g_cur >= 0) ? &g_proc[g_cur] : 0; }

struct vx_proc *sched_get(int pid)
{
    u32 i;
    for (i = 0; i < VX_MAX_PROC; i++)
        if (g_proc[i].state != PS_FREE && g_proc[i].pid == (u8)pid) return &g_proc[i];
    return 0;
}

void sched_init(void)
{
    u32 i;
    for (i = 0; i < VX_MAX_PROC; i++) {
        g_proc[i].state = PS_FREE;
        g_proc[i].pid = 0;
        vx_mmu_reset(&g_proc[i].mmu);
    }
    g_run = 0; g_cur = -1; g_rr = 0; g_ticks = 0;
}

/* ===================== loader ===================== */
static void code_write(struct vx_mmu *m, u32 word_index, u32 val)
{
    u32 page = VX_CODE_PAGE0 + (word_index >> 8);
    u8 *base = vx_mmu_page(m, page);
    u32 off  = (word_index & 255u) * 4u;
    if (!base) return;
    base[off + 0] = (u8)(val      );
    base[off + 1] = (u8)(val >>  8);
    base[off + 2] = (u8)(val >> 16);
    base[off + 3] = (u8)(val >> 24);
}

static void mem_copy_to(struct vx_mmu *m, u32 first_page, const void *src, u32 len)
{
    const u8 *s = (const u8 *)src;
    u32 i;
    for (i = 0; i < len; i++) {
        u32 pg  = first_page + (i >> VX_PAGE_SHIFT);
        u8 *p   = vx_mmu_page(m, pg);
        if (!p) continue;
        p[i & (VX_PAGE_SIZE - 1)] = s[i];
    }
}

/* Load an image into a task slot.  Returns 0, or a negative error code:
 *  -1 no free slot, -2 image invalid, -3 unresolved external symbol,
 *  -4 out of physical pages, -5 code does not fit. */
static int proc_load(struct vx_proc *p, const char *name, const void *blob, u32 len)
{
    struct vx_img im;
    int e;
    u32 i, pages;

    e = vx_img_parse(blob, len, &im);
    if (e != 0) return -2;

    vx_mmu_reset(&p->mmu);

    /* --- code: R+X, never writable by the task ----------------------------- */
    pages = (im.code_words * 4u + VX_PAGE_SIZE - 1) / VX_PAGE_SIZE;
    if (pages == 0) pages = 1;
    if (pages > VX_CODE_PAGES) return -5;
    for (i = 0; i < pages; i++)
        if (vx_page_map(&p->mmu, VX_CODE_PAGE0 + i, PTE_R | PTE_X) != 0) return -4;
    mem_copy_to(&p->mmu, VX_CODE_PAGE0, im.code, im.code_words * 4u);

    /* --- rodata: read only ------------------------------------------------- */
    if (im.ro_len) {
        pages = (im.ro_len + VX_PAGE_SIZE - 1) / VX_PAGE_SIZE;
        for (i = 0; i < pages; i++)
            if (vx_page_map(&p->mmu, VX_RO_PAGE0 + i, PTE_R) != 0) return -4;
        mem_copy_to(&p->mmu, VX_RO_PAGE0, im.ro, im.ro_len);
    }

    /* --- data + bss: read/write ------------------------------------------- */
    if (im.data_len + im.bss_len) {
        pages = (im.data_len + im.bss_len + VX_PAGE_SIZE - 1) / VX_PAGE_SIZE;
        for (i = 0; i < pages; i++)
            if (vx_page_map(&p->mmu, VX_DATA_PAGE0 + i, PTE_R | PTE_W) != 0) return -4;
        if (im.data_len)
            mem_copy_to(&p->mmu, VX_DATA_PAGE0, im.data, im.data_len);
    }

    /* --- stack: read/write, always mapped so overflow hits a guard page ---- */
    for (i = 0; i < VX_STACK_PAGES; i++)
        if (vx_page_map(&p->mmu, VX_STACK_PAGE0 + i, PTE_R | PTE_W) != 0) return -4;

    /* --- resolve external symbols: every SYS immediate gets its native id --- */
    for (i = 0; i < im.npatch; i++) {
        u32 word = im.patch[i * 2 + 0];
        u32 sym  = im.patch[i * 2 + 1];
        const char *sname;
        int id;
        if (sym >= im.nsyms || word >= im.code_words) return -2;
        sname = im.syms + sym * VX_SYM_LEN;
        id = vx_native_id(sname);
        if (id < 0) return -3;
        code_write(&p->mmu, word, (u32)id);
    }

    /* --- register file ---------------------------------------------------- */
    for (i = 0; i < 16; i++) p->vm.reg[i] = 0;
    p->vm.pc              = im.entry;
    p->vm.flags           = 0;
    p->vm.reason          = VX_R_QUANTUM;
    p->vm.fault           = VX_F_NONE;
    p->vm.trap_addr       = 0;
    p->vm.code_words      = (u16)im.code_words;
    p->vm.cur_code_page   = 0xFFFF;
    p->vm.reg[13]         = VX_STACK_TOP - 4;        /* sp */
    p->vm.reg[15]         = im.code_words;           /* RET out of main exits */
    p->heap_top           = VX_HEAP_BASE;
    p->exit_code          = 0;
    p->reusable           = 0;
    p->wake               = 0;
    p->slice              = 0;
    p->total              = 0;
    ks_copy(p->name, name, sizeof(p->name));
    return 0;
}

int sched_spawn(const char *name, const void *image, u32 len, u8 reusable)
{
    u32 i;
    struct vx_proc *p = 0;
    int e;

    for (i = 1; i < VX_MAX_PROC; i++)            /* slot 0 is the idle slot */
        if (g_proc[i].state == PS_FREE) { p = &g_proc[i]; break; }
    if (!p) return -1;

    e = proc_load(p, name, image, len);
    if (e != 0) {
        vx_mmu_release(&p->mmu);
        p->state = PS_FREE;
        return e;
    }
    p->pid         = (u8)(i + 1);
    p->state       = PS_READY;
    p->reusable    = reusable;
    return (int)p->pid;
}

/* ===================== scheduler ===================== */
static void wake_sleepers(void)
{
    u32 i, now = port_time_ms();
    for (i = 0; i < VX_MAX_PROC; i++)
        if (g_proc[i].state == PS_SLEEP && (i32)(now - g_proc[i].wake) >= 0)
            g_proc[i].state = PS_READY;
}

int sched_runnable(void)
{
    u32 i;
    for (i = 1; i < VX_MAX_PROC; i++)
        if (g_proc[i].state == PS_READY || g_proc[i].state == PS_RUNNING) return 1;
    return 0;
}

static int pick_next(void)
{
    u32 k;
    for (k = 1; k <= VX_MAX_PROC; k++) {
        u32 i = (g_rr + k) % VX_MAX_PROC;
        if (i == 0) continue;                    /* slot 0 is not a task */
        if (g_proc[i].state == PS_READY) { g_rr = i; return (int)i; }
    }
    return -1;
}

static void report_death(struct vx_proc *p, const char *why)
{
    k_puts("[pid ");
    k_putint(p->pid);
    k_puts(" ");
    k_puts(p->name);
    k_puts("] ");
    k_puts(why);
    k_crlf();
}

static void finish(struct vx_proc *p, u8 code, const char *why)
{
    p->exit_code = code;
    p->state = PS_ZOMBIE;
    p->reusable = 0;
    vx_mmu_release(&p->mmu);                    /* frames go back to the pool */
    report_death(p, why);
}

void sched_step(void)
{
    struct vx_proc *p;
    u8 r;

    wake_sleepers();

    g_cur = pick_next();
    if (g_cur < 0) { g_run = 0; port_idle(); return; }

    p = &g_proc[g_cur];
    p->state = PS_RUNNING;
    g_run = p;

    r = vx_exec(&p->vm, &p->mmu, VX_QUANTUM);

    p->slice = p->vm.step;
    p->total += p->vm.step;
    g_ticks++;
    g_run = 0;
    g_cur = -1;

    switch (r) {
    case VX_R_QUANTUM:
    case VX_R_YIELD:
        p->state = PS_READY;                    /* rotate: fair sharing */
        break;
    case VX_R_SLEEP:
        p->state = PS_SLEEP;
        break;
    case VX_R_WAIT:
        p->state = PS_WAIT;
        break;
    case VX_R_EXIT:
        finish(p, p->exit_code, "finished");
        break;
    case VX_R_SYSEXIT:
        finish(p, p->exit_code, "exited");
        break;
    case VX_R_TRAP:
    default:
    {
        char msg[64];
        u32 n = 0;
        const char *fs = vx_fault_name(p->vm.fault);
        k_puts("[pid ");
        k_putint(p->pid);
        k_puts(" ");
        k_puts(p->name);
        k_puts("] TRAPPED: ");
        k_puts(fs);
        k_puts(" at 0x");
        k_puthex(p->vm.trap_addr);
        k_puts(" pc=0x");
        k_puthex(p->vm.pc);
        k_crlf();
        (void)msg; (void)n;
        finish(p, 0xFF, "killed by the MMU");
        break;
    }
    }
}

void sched_reap(void)
{
    u32 i;
    for (i = 1; i < VX_MAX_PROC; i++)
        if (g_proc[i].state == PS_ZOMBIE) {
            vx_mmu_release(&g_proc[i].mmu);
            g_proc[i].state = PS_FREE;
            g_proc[i].pid = 0;
            g_proc[i].name[0] = 0;
        }
}

void sched_kill(int pid)
{
    struct vx_proc *p = sched_get(pid);
    if (!p || p == g_run) return;               /* self-kill is handled by SYS */
    if (p->reusable) return;                    /* module contexts stay loaded */
    vx_mmu_release(&p->mmu);
    p->state = PS_ZOMBIE;
    p->exit_code = 0xFE;
    report_death(p, "killed");
}

void sched_kill_all(void)
{
    u32 i;
    for (i = 1; i < VX_MAX_PROC; i++) {
        if (g_proc[i].state == PS_FREE || g_proc[i].state == PS_ZOMBIE) continue;
        if (g_proc[i].reusable) continue;
        vx_mmu_release(&g_proc[i].mmu);
        g_proc[i].state = PS_FREE;
        g_proc[i].pid = 0;
    }
}

u32 sched_ticks(void) { return g_ticks; }
