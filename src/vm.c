/* vm.c - VX-32 interpreter and the software MMU.
 *
 * The interpreter is deliberately simple: one big switch, fixed width
 * instructions, every memory touch funnelled through the page table.  That
 * is what buys the isolation - a task literally cannot form an address the
 * MMU has not agreed to, so a wild pointer kills the task and nothing else.
 */
#include "vx_vm.h"
#include "vx_sched.h"

/* ------------------------------------------------------- physical frames -- */
/* The whole of "physical memory" available to tasks. 1 KB frames, allocated
 * from a bitmap-less table: VX_PHYS_PAGES is small enough to scan.          */
static u8  g_pool[VX_PHYS_PAGES * VX_PAGE_SIZE];
u8 vx_frame_used[VX_PHYS_PAGES];

#define FRAME_PTR(f)    (&g_pool[(f) << VX_PAGE_SHIFT])

static u8 *page_ptr(u16 pte) { return FRAME_PTR(PTE_FRAME(pte)); }

u32 vx_phys_pages_free(void)
{
    u32 i, n = 0;
    for (i = 0; i < VX_PHYS_PAGES; i++) if (!vx_frame_used[i]) n++;
    return n;
}

int vx_frame_alloc(void)
{
    u32 i;
    for (i = 0; i < VX_PHYS_PAGES; i++) {
        if (!vx_frame_used[i]) { vx_frame_used[i] = 1; return (int)i; }
    }
    return -1;
}

void vx_frame_free(int f)
{
    if (f >= 0 && f < (int)VX_PHYS_PAGES) {
        u32 i;
        for (i = 0; i < VX_PAGE_SIZE; i++) g_pool[(f << VX_PAGE_SHIFT) + i] = 0;
        vx_frame_used[f] = 0;
    }
}

u8 *vx_frame_ptr(int f)
{
    if (f < 0 || f >= (int)VX_PHYS_PAGES) return 0;
    return FRAME_PTR(f);
}

/* A frame for a page the kernel is about to fill: if the pool is empty, ask
 * swap to push a live page out first.  That is the only place memory pressure
 * becomes visible, so it is also the only place that has to react to it. */
static int frame_alloc(void)
{
    int f = vx_frame_alloc();
    if (f >= 0) return f;
    if (vx_swap_evict(0) > 0) return vx_frame_alloc();
    return -1;
}

static void frame_free(int f) { vx_frame_free(f); }

/* ------------------------------------------------------------------ MMU --- */
void vx_mmu_reset(struct vx_mmu *m)
{
    u32 i;
    for (i = 0; i < VX_VIRT_PAGES; i++) m->pte[i] = 0;
}

/* Map a virtual page onto a fresh physical frame. 0 = ok, -1 = out of memory. */
int vx_page_map(struct vx_mmu *m, u32 vpage, u8 rights)
{
    int f;
    if (vpage >= VX_VIRT_PAGES) return -1;
    if (m->pte[vpage]) {
        if (PTE_IS_SWAPPED(m->pte[vpage])) {
            /* bring it back if we can, otherwise just re-right the swap entry */
            m->pte[vpage] = (u16)((m->pte[vpage] & 0xFF00u) | (rights & 0x0F));
            if (vx_swap_in(m, vpage) > 0 && m->pte[vpage]) return 0;
            return 0;
        }
        /* already mapped: re-right */
        m->pte[vpage] = (u16)((m->pte[vpage] & 0xFFF0u) | (rights & 0x0F));
        return 0;
    }
    f = frame_alloc();
    if (f < 0) return -1;
    m->pte[vpage] = (u16)(((u32)f << 4) | (rights & 0x0F));
    return 0;
}

void vx_mmu_release(struct vx_mmu *m)
{
    u32 i;
    for (i = 0; i < VX_VIRT_PAGES; i++) {
        if (!m->pte[i]) continue;
        if (PTE_IS_SWAPPED(m->pte[i])) vx_swap_release_slot(PTE_SWAP_SLOT(m->pte[i]));
        else                           frame_free((int)PTE_FRAME(m->pte[i]));
        m->pte[i] = 0;
    }
}

static const char *const g_fault_names[] = {
    "none", "fetch from unmapped page", "fetch from non-executable page",
    "read from unmapped page", "read from non-readable page",
    "write to unmapped page", "write to read-only page",
    "illegal instruction", "illegal register", "divide by zero",
    "bad pointer", "call depth exceeded"
};

const char *vx_fault_name(u8 fault)
{
    if (fault >= VX_ARRAY_LEN(g_fault_names)) return "?";
    return g_fault_names[fault];
}

/* Fault codes for each access type, split into unmapped / no-permission. */
static u8 fault_of(int kind, int noperm)
{
    switch (kind) {
    case 0: return noperm ? VX_F_FETCH_NOEXEC   : VX_F_FETCH_UNMAPPED;
    case 1: return noperm ? VX_F_READ_NOPERM    : VX_F_READ_UNMAPPED;
    default:return noperm ? VX_F_WRITE_NOPERM   : VX_F_WRITE_UNMAPPED;
    }
}

/* The heart of the protection: virtual -> physical, or a fault.
 * kind: 0 = fetch(X) 1 = read(R) 2 = write(W). */
static u8 *xlate(struct vx_mmu *m, u32 va, int kind, struct vx_vm *vm)
{
    u16 pte;
    u8  need;

    if (va >= VX_VA_LIMIT) {
        if (vm) { vm->trap_addr = va; vm->fault = fault_of(kind, 0); }
        return 0;
    }
    pte = m->pte[va >> VX_PAGE_SHIFT];
    if (!pte) {
        if (vm) { vm->trap_addr = va; vm->fault = fault_of(kind, 0); }
        return 0;
    }
    need = (kind == 0) ? PTE_X : (kind == 1) ? PTE_R : PTE_W;
    if (!(PTE_RIGHTS(pte) & need)) {
        if (vm) { vm->trap_addr = va; vm->fault = fault_of(kind, 1); }
        return 0;
    }
    if (PTE_IS_SWAPPED(pte)) {
        /* Demand paging: the page is on the swap device.  Pull it back; only
         * if that fails (no swap space, no victim) is this a real fault. */
        if (vx_swap_in(m, va >> VX_PAGE_SHIFT) > 0) {
            pte = m->pte[va >> VX_PAGE_SHIFT];
            if (pte && !PTE_IS_SWAPPED(pte) && (PTE_RIGHTS(pte) & need))
                return page_ptr(pte) + (va & (VX_PAGE_SIZE - 1));
        }
        if (vm) { vm->trap_addr = va; vm->fault = fault_of(kind, 0); }
        return 0;
    }
    return page_ptr(pte) + (va & (VX_PAGE_SIZE - 1));
}

/* Multi byte accesses may straddle a page boundary; walk them byte by byte
 * when they do, which keeps the fast path a single translate. */
static int mem_access(struct vx_mmu *m, u32 va, int kind, u32 len,
                      u32 *val, struct vx_vm *vm)
{
    u8 *p;
    u32 i, acc = 0;

    p = xlate(m, va, kind, vm);
    if (!p) return -1;
    if ((va & (VX_PAGE_SIZE - 1)) + len <= VX_PAGE_SIZE) {
        for (i = 0; i < len; i++) acc |= ((u32)p[i]) << (i * 8);
        if (kind == 2) for (i = 0; i < len; i++) p[i] = (u8)((*val) >> (i * 8));
        *val = acc;
        return 0;
    }
    for (i = 0; i < len; i++) {
        p = xlate(m, va + i, kind, vm);
        if (!p) return -1;
        acc |= ((u32)p[0]) << (i * 8);
    }
    if (kind == 2) {
        for (i = 0; i < len; i++) {
            p = xlate(m, va + i, kind, vm);
            if (!p) return -1;
            p[0] = (u8)((*val) >> (i * 8));
        }
    }
    *val = acc;
    return 0;
}

/* ---- exported virtual memory helpers (loader, syscalls, shell) ---- */
/* Kernel-side access to a mapped page, ignoring its rights: the loader needs
 * this to fill code pages that are, once loaded, execute-only.  Tasks never
 * reach it - there is no opcode that exposes a physical pointer. */
u8 *vx_mmu_page(struct vx_mmu *m, u32 vpage)
{
    if (vpage >= VX_VIRT_PAGES) return 0;
    if (!m->pte[vpage]) return 0;
    if (PTE_IS_SWAPPED(m->pte[vpage])) {
        /* the kernel wants the bytes: bring the page back first */
        if (vx_swap_in(m, vpage) <= 0) return 0;
        if (!m->pte[vpage] || PTE_IS_SWAPPED(m->pte[vpage])) return 0;
    }
    return page_ptr(m->pte[vpage]);
}

int vx_virt_read32(struct vx_mmu *m, u32 va, u32 *out)
{
    return mem_access(m, va, 1, 4, out, 0) == 0 ? 0 : -1;
}

int vx_virt_write32(struct vx_mmu *m, u32 va, u32 v)
{
    u32 t = v;
    return mem_access(m, va, 2, 4, &t, 0) == 0 ? 0 : -1;
}

int vx_virt_read(struct vx_mmu *m, u32 va, void *dst, u32 len)
{
    u8 *d = (u8 *)dst;
    u32 i;
    for (i = 0; i < len; i++) {
        u8 *p = xlate(m, va + i, 1, 0);
        if (!p) return -1;
        d[i] = p[0];
    }
    return 0;
}

int vx_virt_write(struct vx_mmu *m, u32 va, const void *src, u32 len)
{
    const u8 *s = (const u8 *)src;
    u32 i;
    for (i = 0; i < len; i++) {
        u8 *p = xlate(m, va + i, 2, 0);
        if (!p) return -1;
        p[0] = s[i];
    }
    return 0;
}

/* --------------------------------------------------------------- decode --- */
#define RD(a)     ((a) & 15u)
#define OP_A(w)   (((w) >>  8) & 0xFFu)
#define OP_B(w)   (((w) >> 16) & 0xFFu)
#define OP_C(w)   (((w) >> 24) & 0xFFu)
#define OP_CODE(w) ((w) & 0xFFu)

#define SP 13
#define FP 14
#define LR 15

static int trap(struct vx_vm *vm, u8 fault)
{
    vm->fault = fault;
    vm->reason = VX_R_TRAP;
    return -1;
}

/* Fetch one instruction word, honouring execute permission.  The current
 * code page is cached so the common case is a single compare. */
static int fetch(struct vx_vm *vm, struct vx_mmu *m, u32 word, u32 *out)
{
    u32 page = word >> 8;                      /* 256 words per 1 KB page */
    u32 va   = VX_CODE_BASE + word * 4;

    if (word >= vm->code_words) { trap(vm, VX_F_FETCH_UNMAPPED); return -1; }
    if (page != vm->cur_code_page) {
        if (!xlate(m, va, 0, vm)) {
            u16 pt = m->pte[va >> VX_PAGE_SHIFT];
            /* a swap entry that could not be paged back in is a real fault,
             * not a permission problem */
            vm->fault = fault_of(0, pt != 0 && !PTE_IS_SWAPPED(pt));
            vm->reason = VX_R_TRAP;
            return -1;
        }
        vm->cur_code_page = (u16)page;
    }
    return mem_access(m, va, 1, 4, out, vm);   /* page already validated X */
}

/* ------------------------------------------------------------ interpreter -- */
/* vx_exec(): run up to `budget` instructions. */
u8 vx_exec(struct vx_vm *vm, struct vx_mmu *m, u32 budget)
{
    u32 w, imm, a, b, c, op, t, u;
    i32 s1, s2;

    vm->reason = VX_R_QUANTUM;
    for (vm->step = 0; vm->step < budget; ) {

        if (fetch(vm, m, vm->pc, &w) != 0) return vm->reason;
        op = OP_CODE(w); a = OP_A(w); b = OP_B(w); c = OP_C(w);
        vm->pc++;
        vm->step++;

        switch (op) {

        /* ---------------- control ---------------- */
        case OP_HALT:  vm->reason = VX_R_EXIT;  return VX_R_EXIT;
        case OP_NOP:   break;
        case OP_YIELD: vm->reason = VX_R_YIELD; return VX_R_YIELD;

        /* ---------------- moves ---------------- */
        case OP_MOV:  if (RD(a) == 15) goto badreg; vm->reg[RD(a)] = vm->reg[RD(b)]; break;
        case OP_DUP:  if (RD(a) == 15) goto badreg; vm->reg[RD(a)] = vm->reg[RD(b)]; break;
        case OP_MOVI: if (RD(a) == 15) goto badreg; vm->reg[RD(a)] = c; break;
        case OP_LDI:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            if (RD(a) == 15) goto badreg;
            vm->reg[RD(a)] = imm;
            break;
        case OP_LEA:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            if (RD(a) == 15) goto badreg;
            vm->reg[RD(a)] = vm->reg[RD(b)] + imm;
            break;

        /* ---------------- 3 register arithmetic ---------------- */
        case OP_ADD: vm->reg[RD(a)] = vm->reg[RD(b)] + vm->reg[RD(c)]; break;
        case OP_SUB: vm->reg[RD(a)] = vm->reg[RD(b)] - vm->reg[RD(c)]; break;
        case OP_MUL: vm->reg[RD(a)] = vm->reg[RD(b)] * vm->reg[RD(c)]; break;
        case OP_DIV:
            if (vm->reg[RD(c)] == 0) { trap(vm, VX_F_DIVZERO); return vm->reason; }
            s1 = (i32)vm->reg[RD(b)]; s2 = (i32)vm->reg[RD(c)];
            vm->reg[RD(a)] = (s1 == (i32)0x80000000u && s2 == -1) ? (u32)s1
                                                       : (u32)(s1 / s2);
            break;
        case OP_REM:
            if (vm->reg[RD(c)] == 0) { trap(vm, VX_F_DIVZERO); return vm->reason; }
            s1 = (i32)vm->reg[RD(b)]; s2 = (i32)vm->reg[RD(c)];
            vm->reg[RD(a)] = (s1 == (i32)0x80000000u && s2 == -1) ? 0u
                                                       : (u32)(s1 % s2);
            break;
        case OP_AND: vm->reg[RD(a)] = vm->reg[RD(b)] & vm->reg[RD(c)]; break;
        case OP_OR:  vm->reg[RD(a)] = vm->reg[RD(b)] | vm->reg[RD(c)]; break;
        case OP_XOR: vm->reg[RD(a)] = vm->reg[RD(b)] ^ vm->reg[RD(c)]; break;
        case OP_SHL: vm->reg[RD(a)] = vm->reg[RD(b)] << (vm->reg[RD(c)] & 31); break;
        case OP_SHR: vm->reg[RD(a)] = vm->reg[RD(b)] >> (vm->reg[RD(c)] & 31); break;
        case OP_SAR: vm->reg[RD(a)] = (u32)((i32)vm->reg[RD(b)] >> (vm->reg[RD(c)] & 31)); break;

        /* ---------------- immediate arithmetic ---------------- */
        case OP_ADDI: case OP_SUBI: case OP_MULI: case OP_DIVI: case OP_REMI:
        case OP_ANDI: case OP_ORI: case OP_XORI:
        case OP_SHLI: case OP_SHRI: case OP_SARI:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            t = vm->reg[RD(b)];
            switch (op) {
            case OP_ADDI: vm->reg[RD(a)] = t + imm; break;
            case OP_SUBI: vm->reg[RD(a)] = t - imm; break;
            case OP_MULI: vm->reg[RD(a)] = t * imm; break;
            case OP_DIVI:
                if (imm == 0) { trap(vm, VX_F_DIVZERO); return vm->reason; }
                s1 = (i32)t; s2 = (i32)imm;
                vm->reg[RD(a)] = (s1 == (i32)0x80000000u && s2 == -1) ? (u32)s1
                                                           : (u32)(s1 / s2);
                break;
            case OP_REMI:
                if (imm == 0) { trap(vm, VX_F_DIVZERO); return vm->reason; }
                s1 = (i32)t; s2 = (i32)imm;
                vm->reg[RD(a)] = (s1 == (i32)0x80000000u && s2 == -1) ? 0u
                                                           : (u32)(s1 % s2);
                break;
            case OP_ANDI: vm->reg[RD(a)] = t & imm; break;
            case OP_ORI:  vm->reg[RD(a)] = t | imm; break;
            case OP_XORI: vm->reg[RD(a)] = t ^ imm; break;
            case OP_SHLI: vm->reg[RD(a)] = t << (imm & 31); break;
            case OP_SHRI: vm->reg[RD(a)] = t >> (imm & 31); break;
            case OP_SARI: vm->reg[RD(a)] = (u32)((i32)t >> (imm & 31)); break;
            }
            break;

        /* ---------------- unary ---------------- */
        case OP_NEG: vm->reg[RD(a)] = (u32)(-(i32)vm->reg[RD(b)]); break;
        case OP_NOT: vm->reg[RD(a)] = ~vm->reg[RD(b)]; break;

        /* ---------------- comparisons ---------------- */
        case OP_CMP:
            s1 = (i32)vm->reg[RD(a)]; s2 = (i32)vm->reg[RD(b)];
            vm->flags = 0;
            if (vm->reg[RD(a)] == vm->reg[RD(b)]) vm->flags |= VX_FZ;
            if (s1 <  s2) vm->flags |= VX_FN;
            if (vm->reg[RD(a)] < vm->reg[RD(b)]) vm->flags |= VX_FC;
            break;
        case OP_CMPI:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            t = vm->reg[RD(a)];
            s1 = (i32)t; s2 = (i32)imm;
            vm->flags = 0;
            if (t == imm) vm->flags |= VX_FZ;
            if (s1 < s2)  vm->flags |= VX_FN;
            if (t < imm)  vm->flags |= VX_FC;
            break;

        /* ---------------- jumps ---------------- */
        case OP_JMP: case OP_JEQ: case OP_JNE: case OP_JLT: case OP_JLE:
        case OP_JGT: case OP_JGE: case OP_JAE: case OP_JBE: case OP_JA: case OP_JB:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            {
                int take = 0;
                u32 f = vm->flags;
                switch (op) {
                case OP_JMP: take = 1; break;
                case OP_JEQ: take = (f & VX_FZ) != 0; break;
                case OP_JNE: take = (f & VX_FZ) == 0; break;
                case OP_JLT: take = (f & VX_FN) != 0; break;
                case OP_JLE: take = (f & (VX_FN | VX_FZ)) != 0; break;
                case OP_JGT: take = (f & (VX_FN | VX_FZ)) == 0; break;
                case OP_JGE: take = (f & VX_FN) == 0; break;
                case OP_JB:  take = (f & VX_FC) != 0; break;
                case OP_JAE: take = (f & VX_FC) == 0; break;
                case OP_JBE: take = (f & (VX_FC | VX_FZ)) != 0; break;
                case OP_JA:  take = (f & (VX_FC | VX_FZ)) == 0; break;
                }
                if (take) {
                    vm->pc = imm;
                    /* land in a new code page: force re-validation next fetch */
                    if ((imm >> 8) != vm->cur_code_page) vm->cur_code_page = 0xFFFF;
                }
            }
            break;

        /* ---------------- calls ---------------- */
        case OP_CALL:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            vm->reg[LR] = vm->pc;
            vm->pc = imm;
            if ((imm >> 8) != vm->cur_code_page) vm->cur_code_page = 0xFFFF;
            break;
        case OP_CALLR:
            t = vm->reg[RD(a)];
            vm->reg[LR] = vm->pc;
            vm->pc = t;
            vm->cur_code_page = 0xFFFF;
            break;
        case OP_RET:
            vm->pc = vm->reg[LR];
            if (vm->pc >= vm->code_words) {          /* returned out of main() */
                vm->reason = VX_R_EXIT;
                return VX_R_EXIT;
            }
            vm->cur_code_page = 0xFFFF;
            break;

        /* ---------------- loads ---------------- */
        case OP_LDW: case OP_LDH: case OP_LDB: case OP_LDSH: case OP_LDSB:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            t = vm->reg[RD(b)] + imm;
            u = (op == OP_LDW) ? 4 : (op == OP_LDB || op == OP_LDSB) ? 1 : 2;
            if (mem_access(m, t, 1, u, &imm, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            if (op == OP_LDB) imm &= 0xFFu;
            if (op == OP_LDH) imm &= 0xFFFFu;
            if (op == OP_LDSB && (imm & 0x80u))   imm |= 0xFFFFFF00u;
            if (op == OP_LDSH && (imm & 0x8000u)) imm |= 0xFFFF0000u;
            vm->reg[RD(a)] = imm;
            break;
        case OP_LDI_A:      /* rd = [rb]  (word load, no immediate) */
            t = vm->reg[RD(b)];
            if (mem_access(m, t, 1, 4, &imm, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            vm->reg[RD(a)] = imm;
            break;

        /* ---------------- stores ---------------- */
        case OP_STW: case OP_STH: case OP_STB:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            t = vm->reg[RD(a)] + imm;
            u = vm->reg[RD(b)];
            {
                u32 len = (op == OP_STW) ? 4 : (op == OP_STB) ? 1 : 2;
                if (mem_access(m, t, 2, len, &u, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            }
            break;
        case OP_STI:        /* [ra] = rb (word store, no immediate) */
            t = vm->reg[RD(a)];
            u = vm->reg[RD(b)];
            if (mem_access(m, t, 2, 4, &u, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            break;

        /* ---------------- stack ---------------- */
        case OP_PUSH:
            vm->reg[SP] -= 4;
            u = vm->reg[RD(a)];
            if (mem_access(m, vm->reg[SP], 2, 4, &u, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            break;
        case OP_POP:
            u = 0;
            if (mem_access(m, vm->reg[SP], 1, 4, &u, vm) != 0) { vm->reason = VX_R_TRAP; return vm->reason; }
            vm->reg[SP] += 4;
            vm->reg[RD(a)] = u;
            break;

        /* ---------------- system call ---------------- */
        case OP_SYS:
            if (fetch(vm, m, vm->pc, &imm) != 0) return vm->reason;
            vm->pc++;
            {
                u8 r = vx_syscall(vm, imm);
                if (r != VX_R_QUANTUM) { vm->reason = r; return r; }
            }
            break;

        default:
            trap(vm, VX_F_BADOP);
            return vm->reason;
        }
        continue;
    badreg:
        trap(vm, VX_F_BADREG);
        return vm->reason;
    }
    vm->reason = VX_R_QUANTUM;
    return VX_R_QUANTUM;
}

/* --- disassembler support (tools + debug output) --- */
const char *vx_op_name(u8 op)
{
    static const char *n[] = { "HALT", "NOP", "YIELD", "MOV", "LDI", "LEA", "MOVI", "ADD", "SUB", "MUL", "DIV", "REM", "AND", "OR", "XOR", "SHL", "SHR", "SAR", "ADDI", "SUBI", "MULI", "DIVI", "REMI", "ANDI", "ORI", "XORI", "SHLI", "SHRI", "SARI", "NEG", "NOT", "CMP", "CMPI", "JMP", "JEQ", "JNE", "JLT", "JLE", "JGT", "JGE", "JAE", "JBE", "JA", "JB", "CALL", "CALLR", "RET", "LDW", "LDH", "LDB", "LDSH", "LDSB", "STW", "STH", "STB", "STI", "LDI_A", "PUSH", "POP", "SYS", "DUP" };
    if (op >= OP_MAX_OPS) return "???";
    return n[op];
}