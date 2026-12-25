/* vx_sched.h - task control blocks and the preemptive round-robin scheduler. */
#ifndef VX_SCHED_H
#define VX_SCHED_H

#include "vx_vm.h"
#include "vx_img.h"

enum vx_pstate {
    PS_FREE = 0,
    PS_READY,
    PS_RUNNING,
    PS_SLEEP,          /* waiting for the wall clock (sleep_ms)            */
    PS_WAIT,           /* blocked in a nested module call                  */
    PS_ZOMBIE          /* finished, waiting for the shell to reap it       */
};

struct vx_proc {
    u8   state;
    u8   pid;
    u8   exit_code;
    u8   reusable;              /* module context: stays loaded             */
    u32  wake;                  /* wake-up time for PS_SLEEP                */
    u32  heap_top;              /* bump allocator for mem_alloc()           */
    u32  slice;                 /* instructions executed so far (stats)     */
    u32  total;                 /* instructions executed lifetime           */
    char name[10];
    struct vx_vm  vm;
    struct vx_mmu mmu;
};

/* ---- scheduler ---- */
void             sched_init(void);
int              sched_spawn(const char *name, const void *image, u32 len, u8 reusable);
struct vx_proc  *sched_current(void);
struct vx_proc  *sched_get(int pid);
struct vx_proc  *sched_slot(u32 i);
int              sched_runnable(void);
void             sched_step(void);          /* run one slice of the current task */
void             sched_reap(void);          /* free ZOMBIE slots                 */
void             sched_kill(int pid);
void             sched_kill_all(void);
u32              sched_ticks(void);

/* the task whose VM is executing right now (syscalls use it for its MMU) */
struct vx_proc  *vx_cur_get(void);
struct vx_proc  *vx_cur_set(struct vx_proc *p);
struct vx_proc  *vx_cur_slot(u32 i);        /* slot -> pointer, no state check */

/* ---- syscall dispatch (implemented in sched.c, called from vm.c) ---- */
u8  vx_syscall(struct vx_vm *vm, u32 id);

/* ---- syscall numbers (the C library ABI) ---- */
enum vx_sys {
    SYS_EXIT = 1, SYS_CON_PUTC, SYS_CON_WRITE, SYS_CON_WRITEINT, SYS_CON_WRITELN,
    SYS_CON_GETC, SYS_TIME, SYS_SLEEP, SYS_YIELD, SYS_PID,
    SYS_GPIO_MODE, SYS_GPIO_WRITE, SYS_GPIO_READ, SYS_GPIO_AREAD,
    SYS_GPIO_AWRITE, SYS_GPIO_TONE, SYS_GPIO_COUNT,
    SYS_HEAP, SYS_FS_SIZE, SYS_FS_READ, SYS_FS_WRITE, SYS_FS_DEL,
    SYS_STR_LEN, SYS_STR_CMP, SYS_STR_COPY, SYS_STR_CAT,
    SYS_MEM_FREE_PAGES, SYS_EXT_HAS, SYS_KILL, SYS_RAND,
    SYS_MAX
};

#endif /* VX_SCHED_H */
