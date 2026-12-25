/* vx_img.h - the .VX / .EXT container format produced by the on-board
 *            C compiler (cc.c) and consumed by the loader.
 *
 * Everything is a flat sequence of 32-bit words (little endian), so the same
 * bytes work on the MCU and in the simulator and can be written straight to
 * the filesystem:
 *
 *   [ header : 12 words ]
 *   [ code   : code_words words ]
 *   [ rodata : ro_len bytes, padded to a word ]
 *   [ data   : data_len bytes, padded to a word ]   (initialised globals)
 *   [ syms   : nsyms * (VX_SYM_LEN bytes) ]         (extern names -> natives)
 *   [ patch  : npatch * { word_index, sym_index } ]
 *   [ export : nexports * { name[VX_SYM_LEN], entry_word } ]   (modules only)
 *
 * A program image has nexports == 0.  An extension module (.EXT) carries the
 * functions other programs may call; installing it makes those names visible
 * to the compiler's linker.
 */
#ifndef VX_IMG_H
#define VX_IMG_H

#include "vx.h"

#define VX_IMG_MAGIC   0x31585621u     /* "!VX1" */
#define VX_IMG_VERSION 2u

/* header words */
enum {
    IH_MAGIC = 0, IH_VERSION, IH_ENTRY, IH_CODE_WORDS,
    IH_RO_LEN, IH_DATA_LEN, IH_BSS_LEN, IH_STACK_LEN,
    IH_NSYMS, IH_NPATCH, IH_NEXPORTS, IH_FLAGS, IH_WORDS
};

#define IMG_PAD4(x) (((x) + 3u) & ~3u)

/* IH_FLAGS bits */
#define VX_IMG_F_MODULE 1u      /* image is an installable extension module */

/* export table entry: name (VX_SYM_LEN) + entry word + argument count.
 * The argument count is what lets the kernel bridge the native ABI (args in
 * r1..r4) and the C ABI (args on the callee's stack). */
#define VX_EXPORT_SIZE (VX_SYM_LEN + 8u)

struct vx_img {
    const u32 *hdr;            /* points at the header inside the blob */
    const u32 *code;           /* code_words words                    */
    const u8  *ro;             /* ro_len bytes                        */
    const u8  *data;           /* data_len bytes                      */
    const char *syms;          /* nsyms * VX_SYM_LEN                  */
    const u32 *patch;          /* npatch * 2 words                    */
    const char *exports;       /* nexports * (VX_SYM_LEN + 4)         */
    u32 code_words, ro_len, data_len, bss_len, stack_len;
    u32 nsyms, npatch, nexports;
    u32 entry;
    u32 total_bytes;
};

/* Parse and sanity check a blob. Returns 0 on success. */
int  vx_img_parse(const void *blob, u32 len, struct vx_img *out);

/* Byte offset of a field inside a blob (for the exporter side) */
u32  vx_img_offset_code(void);
u32  vx_img_offset_ro(const struct vx_img *im);
u32  vx_img_offset_data(const struct vx_img *im);
u32  vx_img_offset_syms(const struct vx_img *im);
u32  vx_img_offset_patch(const struct vx_img *im);
u32  vx_img_offset_exports(const struct vx_img *im);
u32  vx_img_total(const struct vx_img *im);

#endif /* VX_IMG_H */
