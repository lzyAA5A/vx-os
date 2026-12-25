/* vx_cc.h - the on-board C compiler interface.
 *
 * cc_compile() turns a C source text into a .VX image (an in-memory blob that
 * can be written to the filesystem, run, or installed as an extension).
 * The language is the practical subset described in README.md:
 *   int / char / void, pointers, arrays, structs (with . and ->), functions,
 *   recursion, if/else, while, for, break/continue, return, sizeof,
 *   casts, the usual operators, and `extern` declarations that bind to
 *   native library functions (or to functions installed by an extension).
 */
#ifndef VX_CC_H
#define VX_CC_H

#include "vx.h"

/* Compile `src` (len bytes) into `out` (max `outlen`).
 * Returns the image length in bytes, or a negative value on error;
 * cc_error() then returns a human readable message. */
int cc_compile(const char *src, u32 len, void *out, u32 outlen);
const char *cc_error(void);
u32 cc_error_line(void);

/* Same, but every non-static function becomes an export (used by ext.c to
 * build an installable extension module). */
int cc_compile_module(const char *src, u32 len, void *out, u32 outlen);

/* scratch area the compiler emits into; ext.c reuses it for module loading */
u8  *cc_scratch(void);
u32  cc_scratch_size(void);

/* the largest image the compiler can produce */
#define CC_IMG_MAX   4096u

#endif /* VX_CC_H */
