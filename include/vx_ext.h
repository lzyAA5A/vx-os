/* vx_ext.h - installable extension libraries.
 *
 * An extension (.EXT) is a compiled image whose exported functions become new
 * entries in the native library table.  Installing one therefore extends the
 * API that C programs can link against - without reflashing anything:
 *
 *     EXT BUILD MATH.C MATH     builds MATH.C, exports every non-static
 *                               function, installs the module
 *     EXT INSTALL MATH.EXT      loads a module from the filesystem
 *     EXT LIST                  shows installed modules and their symbols
 *     EXT DEL MATH              unloads it again
 *
 * Each module runs in its own protected VM context (a hidden task), so an
 * extension is isolated exactly like an ordinary program: a bad pointer in a
 * library kills the calling task, never the kernel.
 */
#ifndef VX_EXT_H
#define VX_EXT_H

#include "vx.h"
#include "vx_vm.h"

struct vx_module {
    u8   used;
    char name[12];
    int  pid;                 /* pid of the module's VM context        */
    u8   nfunc;
    struct {
        char name[VX_SYM_LEN];
        u16  entry;
    } func[6];
};

void ext_init(void);
u32  ext_count(void);

/* compile `src` and install it as a module named `name`.
 * Returns 0 on success, negative on failure (see ext_error()). */
int  ext_build(const char *name, const char *src, u32 len);
/* install a prebuilt .EXT blob */
int  ext_install(const char *name, const void *blob, u32 len);
int  ext_install_file(const char *fname, const char *modname);
int  ext_uninstall(const char *name);
struct vx_module *ext_find(const char *name);
struct vx_module *ext_at(u32 i);
const char *ext_error(void);

/* called from syslib.c when a task invokes a module-backed native */
u8   vx_module_call(struct vx_vm *vm, u8 mod, u16 entry, u8 nargs, u32 *ret);

/* provided by cc.c so module loading can reuse the compiler's scratch area */
u8  *cc_scratch(void);
u32  cc_scratch_size(void);

#endif /* VX_EXT_H */
