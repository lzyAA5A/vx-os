/* swap.c - page swap for the VX-32 MMU.
 *
 * Why: the board has 32 KB of SRAM and the kernel's static data eats most of
 * it, so the VM page pool is only a handful of 1 KB frames (6 on the RA4M1,
 * 12 in the simulator).  A task needs one frame per mapped page - code, data,
 * stack - so without swap you can run about one program at a time.
 *
 * What: a swap slot holds one 1 KB virtual page as EIGHT filesystem blocks
 * (128 B each).  The blocks do not have to be contiguous - they are taken from
 * the filesystem's own free-block bitmap and are not part of any file extent,
 * so DIR never sees them and no file can grow into them.  `SWAP` in the shell
 * reserves pages (8 blocks each); `SWAP 0` gives them back.
 *
 * When a page is pushed out its page-table entry is rewritten as
 * PTE_SWAP_PTE(slot, rights): the rights stay, the frame number is replaced by
 * the slot number.  The VM's translator sees that and calls vx_swap_in(), which
 * loads the page back into a frame and restores a normal entry - the task is
 * not aware of any of this, only slower.
 *
 * Policy (deliberately simple, no clock/LRU):
 *   - eviction picks the page of a SLEEPing task first (it cannot be running),
 *     then of a READY task, and never a code page of the running task; among
 *     that set it takes the lowest (pid, vpage) - deterministic, so a test can
 *     predict it;
 *   - a page holding the faulting vpage is never chosen;
 *   - if nothing can be pushed out, the allocation really fails (memory
 *     protection trap / "out of frames" from the loader).
 *
 * Cost: one 1 KB write to data flash is an erase block program (~5-10 ms on
 * the RA4M1), so swapping is a slow path.  It buys capacity, not speed - and
 * it burns flash write cycles, which is why it is off by default.
 */
#include "vx.h"
#include "vx_vm.h"
#include "vx_fs.h"
#include "vx_sched.h"

struct swap_slot {
    u8 used;
    u8 blk[8];          /* filesystem blocks, 8 x 128 B = one 1 KB page */
    u8 pid;
    u8 vpage;
};

static struct swap_slot g_slot[VX_SWAP_MAX];
static u32 g_pages;             /* swap pages reserved by SWAP */
static u32 g_outs;              /* pages pushed out since boot  */
static u32 g_ins;               /* pages pulled back since boot */
static u32 g_bad;               /* a pte pointed at a slot that was gone */

void swap_init(void)
{
    u32 i;
    struct vx_swaprec *r = fs_swaprec();

    for (i = 0; i < VX_SWAP_MAX; i++) {
        g_slot[i].used = 0;
        g_slot[i].pid = 0;
        g_slot[i].vpage = 0;
    }
    g_pages = 0;
    g_outs = 0;
    g_ins = 0;
    g_bad = 0;

    /* A previous run may have reserved swap blocks.  The pages that were in
     * them are gone (a reset throws the tasks away), so the blocks go back to
     * the filesystem instead of leaking: the reservation is recorded in the
     * metadata for exactly this reason. */
    if (r && r->pages) {
        for (i = 0; i < VX_SWAP_MAX * 8u; i++)
            if (r->blk[i] != 0xFF) fs_blk_free((int)r->blk[i]);
        r->pages = 0;
        for (i = 0; i < VX_SWAP_MAX * 8u; i++) r->blk[i] = 0xFF;
        fs_blk_flush();
    }
}

u32 swap_slots(void)           { return g_pages; }
u32 swap_out_count(void)       { return g_outs; }
u32 swap_in_count(void)        { return g_ins; }
u32 swap_bad_count(void)       { return g_bad; }
u32 swap_reserved_bytes(void)  { return g_pages * 8u * VX_BLOCK; }

u32 swap_used(void)
{
    u32 i, n = 0;
    for (i = 0; i < VX_SWAP_MAX; i++) if (g_slot[i].used) n++;
    return n;
}

/* Reserve `pages` swap pages (= pages * 8 filesystem blocks).  All or nothing:
 * a partial reservation would leave blocks stranded, so everything is rolled
 * back on failure. */
int swap_reserve(u32 pages)
{
    u32 i, k;
    struct vx_swaprec *r = fs_swaprec();
    if (pages > VX_SWAP_MAX) pages = VX_SWAP_MAX;
    swap_release();                          /* start from a clean slate */
    for (i = 0; i < pages; i++) {
        for (k = 0; k < 8u; k++) {
            int b = fs_blk_alloc();
            if (b < 0) {                     /* all or nothing */
                u32 s2, k2;
                for (s2 = 0; s2 < VX_SWAP_MAX; s2++)
                    for (k2 = 0; k2 < 8u; k2++)
                        if (g_slot[s2].blk[k2]) fs_blk_free(g_slot[s2].blk[k2]);
                for (s2 = 0; s2 < VX_SWAP_MAX; s2++) {
                    g_slot[s2].used = 0;
                    for (k2 = 0; k2 < 8u; k2++) g_slot[s2].blk[k2] = 0;
                }
                g_pages = 0;
                if (r) { r->pages = 0; for (s2 = 0; s2 < VX_SWAP_MAX * 8u; s2++) r->blk[s2] = 0xFF; }
                fs_blk_flush();
                return -1;
            }
            g_slot[i].blk[k] = (u8)b;
        }
        g_slot[i].used = 0;                  /* reserved, holding no page yet */
    }
    if (r) {                                 /* remember it across a reboot */
        r->pages = (u8)pages;
        for (i = 0; i < VX_SWAP_MAX; i++)
            for (k = 0; k < 8u; k++)
                r->blk[i * 8u + k] = (i < pages) ? g_slot[i].blk[k] : 0xFF;
    }
    fs_blk_flush();
    g_pages = pages;
    return 0;
}

void swap_release(void)
{
    u32 i, k;
    for (i = 0; i < VX_SWAP_MAX; i++) {
        for (k = 0; k < 8u; k++) {
            if (g_slot[i].blk[k]) fs_blk_free(g_slot[i].blk[k]);
            g_slot[i].blk[k] = 0;
        }
        g_slot[i].used = 0;
        g_slot[i].pid = 0;
        g_slot[i].vpage = 0;
    }
    g_pages = 0;
    {
        struct vx_swaprec *r = fs_swaprec();
        if (r) {
            r->pages = 0;
            for (i = 0; i < VX_SWAP_MAX * 8u; i++) r->blk[i] = 0xFF;
        }
    }
    fs_blk_flush();
}

/* A task died: its swapped pages are garbage now. */
void vx_swap_release_slot(u32 slot)
{
    if (slot < VX_SWAP_MAX) {
        g_slot[slot].used = 0;
        g_slot[slot].pid = 0;
        g_slot[slot].vpage = 0;
    }
}

/* --------------------------------------------------------------- I/O ----- */
static int slot_write(u32 s, const u8 *page)
{
    u32 k;
    for (k = 0; k < 8u; k++)
        if (fs_blk_write(g_slot[s].blk[k], page + k * VX_BLOCK) != 0) return -1;
    return 0;
}

static int slot_read(u32 s, u8 *page)
{
    u32 k;
    for (k = 0; k < 8u; k++)
        if (fs_blk_read(g_slot[s].blk[k], page + k * VX_BLOCK) != 0) return -1;
    return 0;
}

static int slot_alloc(void)
{
    u32 i;
    if (!g_pages) return -1;
    for (i = 0; i < g_pages && i < VX_SWAP_MAX; i++)
        if (!g_slot[i].used) return (int)i;
    return -1;
}

/* ------------------------------------------------------------ page in ---- */
/* Bring one page of `m` back from the swap device.  1 = the entry is normal
 * again, 0 = could not (no slot recorded, no frame, nothing to evict). */
int vx_swap_in(struct vx_mmu *m, u32 vpage)
{
    u16 pte, test;
    u32 slot, rights;
    int f;
    u8 *dst;

    if (vpage >= VX_VIRT_PAGES || !m) return 0;
    pte = m->pte[vpage];
    if (!pte || !PTE_IS_SWAPPED(pte)) return 0;
    slot   = PTE_SWAP_SLOT(pte);
    rights = (u32)(pte & 0x0Fu);
    if (slot >= VX_SWAP_MAX || !g_slot[slot].used) { g_bad++; return 0; }

    f = vx_frame_alloc();
    if (f < 0) {
        if (vx_swap_evict(1) <= 0) return 0;    /* 1: this slot is freed below */
        f = vx_frame_alloc();
        if (f < 0) return 0;
    }
    dst = vx_frame_ptr(f);
    if (!dst || slot_read(slot, dst) != 0) { vx_frame_free(f); return 0; }

    /* the entry must still be the same swap entry (nothing else may have
     * brought it in while we were reading flash) */
    test = m->pte[vpage];
    if (test != pte) { vx_frame_free(f); return 0; }

    m->pte[vpage] = (u16)(((u32)f << 4) | rights);
    g_slot[slot].used = 0;
    g_slot[slot].pid = 0;
    g_slot[slot].vpage = 0;
    g_ins++;
    return 1;
}

/* ----------------------------------------------------------- page out ---- */
static int push_page(struct vx_mmu *m, u32 pid, u32 vpage, int slot)
{
    u8 *src = vx_frame_ptr((int)PTE_FRAME(m->pte[vpage]));
    u8 rights = (u8)(m->pte[vpage] & 0x0Fu);
    if (!src) return -1;
    if (slot_write((u32)slot, src) != 0) return -1;
    vx_frame_free((int)PTE_FRAME(m->pte[vpage]));
    g_slot[slot].used  = 1;
    g_slot[slot].pid   = (u8)pid;
    g_slot[slot].vpage = (u8)vpage;
    m->pte[vpage] = PTE_SWAP_PTE((u32)slot, rights);
    g_outs++;
    return 0;
}

/* Push one live page to the swap device so its frame becomes reusable.
 * Returns 1 if a page moved, 0 if there is nothing to move (no swap space, or
 * every live page belongs to the task that is asking). */
int vx_swap_evict(int freeing_slot)
{
    int slot;
    u32 busy = swap_used();
    u32 i, j;
    int best_state = -1;
    u32 best_pid = 0, best_vpage = 0;
    struct vx_proc *best = 0;

    if (!g_pages) return 0;
    /* Keep one slot free: paging a page back IN needs a slot to park the page
     * it displaces, so an eviction that is not about to free a slot must leave
     * one spare - otherwise the system fills swap completely and then cannot
     * page anything back in (measured: the task just traps). */
    if (busy + (freeing_slot ? 0u : 1u) + 1u > g_pages) return 0;
    if (busy + (freeing_slot ? 0u : 1u) + 1u > VX_SWAP_MAX) return 0;
    slot = slot_alloc();
    if (slot < 0) return 0;

    for (i = 0; i < VX_MAX_PROC; i++) {
        struct vx_proc *p = sched_slot(i);
        int rank;
        if (!p || p->state == PS_FREE || p->state == PS_ZOMBIE) continue;
        if (p == vx_cur_get()) continue;        /* never take the runner apart */
        rank = (p->state == PS_SLEEP) ? 0 : (p->state == PS_WAIT) ? 1 : 2;
        for (j = 0; j < VX_VIRT_PAGES; j++) {
            u16 pte = p->mmu.pte[j];
            if (!pte || PTE_IS_SWAPPED(pte)) continue;
            if (rank < best_state || best_state < 0 ||
                (rank == best_state && (p->pid < best_pid ||
                 (p->pid == best_pid && j < best_vpage)))) {
                best_state = rank; best = p; best_pid = p->pid; best_vpage = j;
            }
        }
    }
    if (!best) return 0;
    return push_page(&best->mmu, best_pid, best_vpage, slot) == 0 ? 1 : 0;
}
