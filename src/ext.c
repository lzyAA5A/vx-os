/* ext.c - installable extension libraries: load, register, call, unload. */
#include "vx_ext.h"
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_img.h"
#include "vx_fs.h"
#include "vx_kern.h"
#include "vx_cc.h"

static struct vx_module g_mod[VX_MAX_MOD];
static char g_errtxt[64];
static u8   g_depth;

const char *ext_error(void) { return g_errtxt; }

void ext_init(void)
{
    u32 i;
    for (i = 0; i < VX_MAX_MOD; i++) {
        g_mod[i].used = 0;
        g_mod[i].name[0] = 0;
        g_mod[i].nfunc = 0;
        g_mod[i].pid = 0;
    }
    g_depth = 0;
    g_errtxt[0] = 0;
}

u32 ext_count(void)
{
    u32 i, n = 0;
    for (i = 0; i < VX_MAX_MOD; i++) if (g_mod[i].used) n++;
    return n;
}

struct vx_module *ext_at(u32 i) { return (i < VX_MAX_MOD) ? &g_mod[i] : 0; }

struct vx_module *ext_find(const char *name)
{
    u32 i;
    for (i = 0; i < VX_MAX_MOD; i++)
        if (g_mod[i].used && ks_ieq(g_mod[i].name, name)) return &g_mod[i];
    return 0;
}

/* ------------------------------------------------------------ install --- */
int ext_install(const char *name, const void *blob, u32 len)
{
    struct vx_img im;
    struct vx_module *m = 0;
    u32 i;
    int pid, e;

    if (vx_img_parse(blob, len, &im) != 0) {
        ks_copy(g_errtxt, "bad module image", sizeof(g_errtxt));
        return -1;
    }
    if (im.nexports == 0) {
        ks_copy(g_errtxt, "module exports nothing", sizeof(g_errtxt));
        return -2;
    }
    for (i = 0; i < VX_MAX_MOD; i++)
        if (!g_mod[i].used) { m = &g_mod[i]; break; }
    if (!m) {
        ks_copy(g_errtxt, "no free module slot", sizeof(g_errtxt));
        return -3;
    }

    /* the module gets its own protected VM context */
    pid = sched_spawn(name, blob, len, 1);
    if (pid < 0) {
        switch (pid) {
        case -1: ks_copy(g_errtxt, "no free task slot", sizeof(g_errtxt)); break;
        case -3: ks_copy(g_errtxt, "module needs an unknown library function", sizeof(g_errtxt)); break;
        case -4: ks_copy(g_errtxt, "out of memory frames", sizeof(g_errtxt)); break;
        default: ks_copy(g_errtxt, "module image rejected", sizeof(g_errtxt)); break;
        }
        return -4;
    }

    /* The module context is only ever entered through vx_module_call(), so park
     * it here: the round-robin scheduler must never pick it up as a task. */
    {
        struct vx_proc *mp = sched_get(pid);
        if (mp) mp->state = PS_WAIT;
    }

    ks_copy(m->name, name, sizeof(m->name));
    m->used = 1;
    m->pid  = pid;
    m->nfunc = 0;

    for (i = 0; i < im.nexports && m->nfunc < VX_ARRAY_LEN(m->func); i++) {
        const char *ename = im.exports + i * VX_EXPORT_SIZE;
        const u8 *ep = (const u8 *)ename;
        u32 entry = (u32)ep[VX_SYM_LEN + 0] |
                    ((u32)ep[VX_SYM_LEN + 1] << 8) |
                    ((u32)ep[VX_SYM_LEN + 2] << 16) |
                    ((u32)ep[VX_SYM_LEN + 3] << 24);
        u8 nargs = ep[VX_SYM_LEN + 4];
        e = vx_native_add_module(ename, nargs, (u8)(m - g_mod), (u16)entry);
        if (e < 0) {
            ks_copy(g_errtxt, "library table full", sizeof(g_errtxt));
            break;
        }
        ks_copy(m->func[m->nfunc].name, ename, VX_SYM_LEN);
        m->func[m->nfunc].entry = (u16)entry;
        m->nfunc++;
    }
    if (m->nfunc == 0) {
        ks_copy(g_errtxt, "no usable exports", sizeof(g_errtxt));
        m->used = 0;
        sched_kill(pid);
        return -5;
    }
    return 0;
}

/* ---------------------------------------------------------- uninstall --- */
int ext_uninstall(const char *name)
{
    struct vx_module *m = ext_find(name);
    if (!m) {
        ks_copy(g_errtxt, "no such module", sizeof(g_errtxt));
        return -1;
    }
    vx_native_remove_module((u8)(m - g_mod));
    if (m->pid) {
        struct vx_proc *p = sched_get(m->pid);
        if (p) { p->reusable = 0; sched_kill(m->pid); }
    }
    m->used = 0; m->pid = 0; m->nfunc = 0; m->name[0] = 0;
    return 0;
}

/* ------------------------------------------------------------- build --- */
int ext_build(const char *name, const char *src, u32 len)
{
    int n = cc_compile_module(src, len, cc_scratch(), cc_scratch_size());
    if (n < 0) {
        ks_copy(g_errtxt, cc_error(), sizeof(g_errtxt));
        return -1;
    }
    return ext_install(name, cc_scratch(), (u32)n);
}

/* -------------------------------------------------------------- call --- */
/* Invoke a module function in the module's own address space.  The caller
 * blocks (synchronously) until the function returns; nesting is bounded. */
u8 vx_module_call(struct vx_vm *vm, u8 mod, u16 entry, u8 nargs, u32 *ret)
{
    struct vx_module *m;
    struct vx_proc *mp, *old;
    struct vx_vm saved;
    u32 sp, i, budget = 400000u;
    u8  fault = VX_F_NONE;
    u32 trap_addr = 0;

    if (mod >= VX_MAX_MOD || !g_mod[mod].used) { vm->fault = VX_F_BADOP; return VX_R_TRAP; }
    m = &g_mod[mod];
    mp = sched_get(m->pid);
    if (!mp || mp->state == PS_FREE || mp->state == PS_ZOMBIE) {
        vm->fault = VX_F_BADOP;
        return VX_R_TRAP;
    }
    if (g_depth >= 3) { vm->fault = VX_F_DEPTH; return VX_R_TRAP; }
    if (nargs > 4) nargs = 4;

    saved = mp->vm;                          /* the module's own state */
    g_depth++;

    /* fresh register file + a clean stack slice for this call */
    for (i = 0; i < 16; i++) mp->vm.reg[i] = 0;
    sp = VX_STACK_TOP - 8u - (u32)g_depth * 256u;

    /* Native ABI -> C ABI: the module function reads its parameters from its
     * own stack, at [fp + 8 + 4*(n-1-i)], so lay them out like a caller would:
     * arg0 deepest, arg(n-1) on top. */
    sp -= 4u * (u32)nargs;
    for (i = 0; i < nargs; i++)
        vx_virt_write32(&mp->mmu, sp + 4u * ((u32)nargs - 1u - i), vm->reg[1 + i]);

    mp->vm.reg[13] = sp;
    mp->vm.reg[14] = sp;
    mp->vm.reg[15] = mp->vm.code_words;      /* RET exits the module call */
    mp->vm.pc      = entry;
    mp->vm.flags   = 0;
    mp->vm.fault   = VX_F_NONE;
    mp->vm.cur_code_page = 0xFFFF;

    old = vx_cur_set(mp);                    /* syscalls inside see the module */
    for (;;) {
        u8 r = vx_exec(&mp->vm, &mp->mmu, 20000u);
        if (r == VX_R_QUANTUM || r == VX_R_YIELD) {
            if (budget < 20000u) { fault = VX_F_DEPTH; break; }
            budget -= 20000u;
            continue;
        }
        if (r == VX_R_SLEEP) {               /* busy wait inside a library */
            while ((i32)(port_time_ms() - mp->wake) < 0) port_idle();
            if (budget < 20000u) { fault = VX_F_DEPTH; break; }
            budget -= 1000u;
            continue;
        }
        if (r == VX_R_TRAP) {
            fault     = mp->vm.fault ? mp->vm.fault : VX_F_BADPTR;
            trap_addr = mp->vm.trap_addr;
        }
        break;
    }
    *ret = mp->vm.reg[0];
    mp->vm = saved;
    g_depth--;
    vx_cur_set(old);

    if (fault != VX_F_NONE) {
        vm->fault = fault;
        vm->trap_addr = trap_addr;
        return (fault == VX_F_DEPTH) ? VX_R_TRAP : VX_R_TRAP;
    }
    return VX_R_QUANTUM;
}

/* module loading helper used by the shell */
int ext_install_file(const char *fname, const char *modname)
{
    static char nb[12];
    u32 n = 0;
    if (!modname || !*modname) {
        /* derive the module name from the file name */
        const char *base = fname;
        const char *p = fname;
        while (*p) { if (*p == '\\' || *p == '/') base = p + 1; p++; }
        ks_copy(nb, base, sizeof(nb));
        {
            u32 k = ks_len(nb);
            if (k > 4 && nb[k - 4] == '.') nb[k - 4] = 0;
        }
        modname = nb;
    }
    if (fs_read_file(fname, cc_scratch(), cc_scratch_size(), &n) != 0) {
        ks_copy(g_errtxt, "cannot read module file", sizeof(g_errtxt));
        return -1;
    }
    return ext_install(modname, cc_scratch(), n);
}
