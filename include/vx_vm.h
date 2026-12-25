/* vx_vm.h - the VX-32 virtual machine: ISA, registers, and the paged
 *            memory-protection unit (MMU) that isolates every task.
 *
 * ---------------------------------------------------------------------------
 * INSTRUCTION FORMAT
 * ---------------------------------------------------------------------------
 * Every instruction is one 32-bit little-endian word, optionally followed by
 * one 32-bit immediate word (I-format).  Fixed width means decoding is a
 * shift and a mask - no variable length fetch logic on the MCU.
 *
 *     31        24 23        16 15         8 7          0
 *    +------------+------------+------------+------------+
 *    |     c      |     b      |     a      |    op      |
 *    +------------+------------+------------+------------+
 *
 *   op  : operation code (see enum below)
 *   a b c: operand bytes; meaning depends on the opcode (documented in the
 *          vx_op comment block).  pc counts in WORDS, so a 2-word
 *          instruction advances pc by 2.
 *
 * REGISTERS  r0..r15 (32 bit)
 *   r0        accumulator / function return value
 *   r1..r4    top level argument registers (native call ABI)
 *   r5..r12   general purpose (compiler temporaries)
 *   r13 (sp)  stack pointer (grows down)
 *   r14 (fp)  frame pointer
 *   r15 (lr)  link register (return address of the last CALL)
 *
 * NATIVE CALL ABI
 *   r1..r4 = arguments, SYS imm = native id, result in r0.
 *
 * MEMORY PROTECTION (the interesting part)
 *   Each process owns a 64-entry page table.  An entry maps one 1 KB virtual
 *   page onto a physical frame from a global pool, carrying R/W/X rights.
 *   Every VM memory access - instruction fetch, load, store, stack push -
 *   goes through vx_xlate(), which validates:
 *       - the virtual page is inside the 64 KB address space,
 *       - the page is actually mapped,
 *       - the access type is permitted by the page's rights
 *   A failure raises a trap instead of touching memory, so a runaway task
 *   can never corrupt the kernel or another task: it is killed and the
 *   offending address + reason are reported to the shell.
 *   Code pages are X-only (write -> fault), data/stack/heap are RW-only
 *   (jump -> fault): W^X is enforced by software, no MPU needed.
 */
#ifndef VX_VM_H
#define VX_VM_H

#include "vx.h"

/* ------------------------------------------------------------------ ISA -- */
enum vx_op {
    /* --- control --- */
    OP_HALT = 0,    /* stop the task                                            */
    OP_NOP,
    OP_YIELD,       /* give up the rest of the time slice                       */

    /* --- moves --- */
    OP_MOV,         /* MOV   a=rd b=rs              rd = rs                     */
    OP_LDI,         /* LDI   a=rd  imm32            rd = imm                    */
    OP_LEA,         /* LEA   a=rd b=rb imm32        rd = rb + imm               */
    OP_MOVI,        /* MOVI  a=rd c=imm8            rd = imm8 (zero extended)   */

    /* --- arithmetic (a=rd b=ra c=rb -> rd = ra op rb) --- */
    OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_REM,
    OP_AND, OP_OR, OP_XOR,
    OP_SHL, OP_SHR, OP_SAR,

    /* --- arithmetic with immediate (a=rd b=ra imm32) --- */
    OP_ADDI, OP_SUBI, OP_MULI, OP_DIVI, OP_REMI,
    OP_ANDI, OP_ORI, OP_XORI,
    OP_SHLI, OP_SHRI, OP_SARI,

    /* --- unary (a=rd b=ra) --- */
    OP_NEG, OP_NOT,

    /* --- compare: sets flags, no destination --- */
    OP_CMP,         /* CMP  a=ra b=rb                                           */
    OP_CMPI,        /* CMPI a=ra imm32                                          */

    /* --- jumps: imm32 = absolute target (word index) --- */
    OP_JMP,         /* JMP  imm                                                 */
    OP_JEQ, OP_JNE, OP_JLT, OP_JLE, OP_JGT, OP_JGE,   /* signed             */
    OP_JAE, OP_JBE, OP_JA, OP_JB,                     /* unsigned           */

    /* --- calls --- */
    OP_CALL,        /* CALL imm  (absolute word index); lr = pc + 2              */
    OP_CALLR,       /* CALLR a=rs   indirect call through register               */
    OP_RET,         /* RET  pc = lr                                             */

    /* --- memory: ld a=rd b=rbase imm32 --- */
    OP_LDW, OP_LDH, OP_LDB, OP_LDSH, OP_LDSB,
    /* --- memory: st a=rbase b=rval imm32;   strd for register value --- */
    OP_STW, OP_STH, OP_STB,
    OP_STI,         /* STI a=rbase b=rval   plain [ra] = rb (no immediate word)  */
    OP_LDI_A,       /* LDI_A a=rd b=rbase  rd = [rb] (no immediate word)        */

    /* --- stack --- */
    OP_PUSH,        /* PUSH a=rs                                                */
    OP_POP,         /* POP  a=rd                                                */

    /* --- system --- */
    OP_SYS,         /* SYS imm = native id; args r1..r4 -> r0                    */
    OP_DUP,         /* DUP  a=rd b=rs - copy (kept for clarity)                  */
    OP_MAX_OPS
};

/* trap / exit reason codes reported back to the kernel */
enum vx_reason {
    VX_R_QUANTUM = 0,   /* time slice elapsed, task is still runnable         */
    VX_R_YIELD,         /* task called YIELD                                  */
    VX_R_EXIT,          /* task returned from entry / HALT                    */
    VX_R_SLEEP,         /* task is sleeping until proc->wake                  */
    VX_R_WAIT,          /* task blocked on another task / native call         */
    VX_R_TRAP,          /* protection violation / illegal instruction          */
    VX_R_SYSEXIT        /* task asked the kernel to terminate it               */
};

/* protection fault kinds, for readable error messages */
enum vx_fault {
    VX_F_NONE = 0,
    VX_F_FETCH_UNMAPPED, VX_F_FETCH_NOEXEC,
    VX_F_READ_UNMAPPED,  VX_F_READ_NOPERM,
    VX_F_WRITE_UNMAPPED, VX_F_WRITE_NOPERM,
    VX_F_BADOP, VX_F_BADREG, VX_F_DIVZERO, VX_F_BADPTR, VX_F_DEPTH
};

struct vx_mmu;   /* owned by the process layer */

/* ----------------------------------------------------------- VM context -- */
struct vx_vm {
    u32 reg[16];
    u32 pc;                 /* word index into the task's code pages         */
    u32 flags;              /* 0=Z 1=N 2=C 3=V                               */
    u32 step;               /* instructions retired in this slice            */
    u16 code_words;         /* length of loaded code, in words               */
    u16 cur_code_page;      /* cached execute permission check (0xFFFF=stale)*/
    u32 trap_addr;          /* faulting virtual address                      */
    u8  reason;             /* last vx_reason                                */
    u8  fault;              /* last vx_fault                                 */
};

/* flags bits */
#define VX_FZ 1u
#define VX_FN 2u
#define VX_FC 4u
#define VX_FV 8u

/* --------------------------------------------------------------- MMU ----- */
/* A process page table: 64 entries, each = (frame << 4) | rights, 0=unmapped.
 * A page that has been swapped out keeps its rights and carries PTE_SWAP plus
 * its swap slot number in bits 8..11 - so page-in is a translation-time event
 * and the task itself never knows. */
#define PTE_FRAME(pte)      ((u32)(pte) >> 4)
#define PTE_RIGHTS(pte)     ((u8)((pte) & 0x0Fu))
#define PTE_SWAP_BIT    0x8000u
#define PTE_IS_SWAPPED(pte) (((pte) & PTE_SWAP_BIT) != 0)
#define PTE_SWAP_SLOT(pte)  (((u32)(pte) >> 8) & 0x0Fu)
#define PTE_SWAP_PTE(slot, rights) \
    ((u16)(PTE_SWAP_BIT | (((slot) & 0x0Fu) << 8) | ((rights) & 0x0Fu)))

struct vx_mmu {
    u16 pte[VX_VIRT_PAGES];
};

/* physical frame pool bookkeeping (kernel global, see vm.c) */
extern u8  vx_frame_used[VX_PHYS_PAGES];

/* Frame allocation, exported for the swap layer (see src/swap.c). */
int  vx_frame_alloc(void);
void vx_frame_free(int f);
u8  *vx_frame_ptr(int f);

/* Swap hooks, implemented in src/swap.c and called from the translation path.
 * vx_swap_in(): bring `vpage` of `m` back into a frame. 1 = done, 0 = no swap
 * space/no victim so the access really is a fault.
 * vx_swap_evict(): push one live page somewhere else to free a frame.
 * Both are no-ops returning 0 when the swap device is not reserved. */
int  vx_swap_in(struct vx_mmu *m, u32 vpage);
int  vx_swap_evict(int freeing_slot);  /* 1 = the caller frees a slot right after */
void vx_swap_release_slot(u32 slot);

/* ------------------------------------------------------------ VM entry -- */
/* Execute up to `budget` instructions. Returns a vx_reason. */
u8  vx_exec(struct vx_vm *vm, struct vx_mmu *mmu, u32 budget);

/* MMU primitives (also used by the loader and the syscall layer) */
void vx_mmu_reset(struct vx_mmu *m);
int  vx_page_map(struct vx_mmu *m, u32 vpage, u8 rights);
void vx_mmu_release(struct vx_mmu *m);
int  vx_virt_read32(struct vx_mmu *m, u32 va, u32 *out);
int  vx_virt_write32(struct vx_mmu *m, u32 va, u32 v);
int  vx_virt_read(struct vx_mmu *m, u32 va, void *dst, u32 len);
int  vx_virt_write(struct vx_mmu *m, u32 va, const void *src, u32 len);
u32  vx_phys_pages_free(void);
u8  *vx_mmu_page(struct vx_mmu *m, u32 vpage);   /* kernel-only raw page ptr */
const char *vx_fault_name(u8 fault);

/* Swap accounting for MEM / the SWAP command (0 when no swap is reserved) */
u32  swap_slots(void);          /* pages the swap device can hold          */
u32  swap_used(void);           /* pages currently swapped out             */
u32  swap_reserved_bytes(void); /* filesystem blocks handed to swap        */
u32  swap_out_count(void);      /* pages pushed out since boot             */
u32  swap_in_count(void);
u32  swap_bad_count(void);  /* pte pointed at a slot that was gone */       /* pages pulled back since boot            */
int  swap_reserve(u32 pages);   /* 0 ok, -1 not enough free blocks         */
void swap_release(void);
void swap_init(void);

#endif /* VX_VM_H */

/* opcode name for disassembly / debug output */
const char *vx_op_name(u8 op);
