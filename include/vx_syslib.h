/* vx_syslib.h - the native library: every function a VM program can call.
 *
 * Calling convention: SYS <native id> with arguments in r1..r4 and the result
 * in r0.  Slots are numbered in registration order, so an extension module
 * installed later simply appends new slots - that is what "installable
 * extension library" means at the ABI level.
 */
#ifndef VX_SYSLIB_H
#define VX_SYSLIB_H

#include "vx_vm.h"

/* slots: 36 builtins plus room for the exports of the installed modules (a
 * module may export up to 6, and VX_MAX_MOD of them may be loaded) */
#define VX_MAX_NAT  48

/* A native returns one of the vx_reason values: VX_R_QUANTUM to continue the
 * task, VX_R_EXIT / VX_R_SLEEP / VX_R_TRAP to stop it. */
typedef u8 (*vx_native_fn)(struct vx_vm *vm, u32 a1, u32 a2, u32 a3, u32 a4, u32 *ret);

enum { NAT_FREE = 0, NAT_C, NAT_MODULE };

struct vx_native {
    u8   kind;
    u8   arity;
    const char *name;
    vx_native_fn fn;      /* NAT_C      */
    u8   mod;             /* NAT_MODULE: module slot                     */
    u16  entry;           /* NAT_MODULE: entry word inside module code    */
};

void              vx_syslib_init(void);
int               vx_native_id(const char *name);
const char       *vx_native_name(u32 id);
const struct vx_native *vx_native_at(u32 id);
int               vx_native_add(const char *name, u8 arity, vx_native_fn fn);
int               vx_native_add_module(const char *name, u8 arity, u8 mod, u16 entry);
void              vx_native_remove_module(u8 mod);

/* Populated by the syscall layer: the task that owns the current VM. */
struct vx_proc   *vx_current_proc(void);

/* read/write helpers that respect page protections of the current task */
int  vx_vm_str(struct vx_vm *vm, u32 va, char *dst, u32 maxlen);

#endif /* VX_SYSLIB_H */
