/* vx_fs.h - a very small DOS-flavoured filesystem (8.3 names, tree, extents).
 *
 * Metadata (1024 B) lives in RAM; file data (24 * 128 B blocks) lives in the
 * platform's backing store (data flash on the board, an image file in the
 * simulator), so the filesystem costs 1 KB of the MCU's 32 KB of SRAM.
 */
#ifndef VX_FS_H
#define VX_FS_H

#include "vx.h"

#define FS_ATTR_FILE 0
#define FS_ATTR_DIR  1
#define FS_ATTR_RO   0x10
#define FS_ROOT      0xFF     /* parent index meaning "root" */

struct vx_file {
    char name[VX_NAME_LEN];   /* 8.3, upper case, NUL terminated */
    u8   attr;
    u8   parent;              /* parent directory index, FS_ROOT = root */
    u16  size;                /* bytes */
    u8   first;               /* first data block */
    u8   nblocks;
    u16  mtime;               /* seconds since boot, for DIR output */
};

/* Which blocks the swap device borrowed.  It lives in the metadata so that a
 * reboot can give them back: swapped-out pages do not survive a reset, but the
 * reservation would leak disk forever if it were only kept in RAM. */
struct vx_swaprec {
    u8 pages;                       /* pages reserved                  */
    u8 blk[VX_SWAP_MAX * 8u];       /* their blocks, 0xFF = unused     */
};

/* metadata block, mirrored in RAM and flushed to the store */
struct vx_fsmeta {
    u32 magic;
    u32 bitmap[2];            /* one bit per data block (VX_NBLOCK = 56 -> 64) */
    u8  nent;
    u8  pad[3];
    struct vx_swaprec swap;
    struct vx_file ent[VX_MAX_ENT];
};

#define FS_META_SIZE  1024u
#define FS_DATA_OFF   FS_META_SIZE

void  fs_init(void);
void  fs_format(void);
int   fs_flush(void);
u32   fs_free_bytes(void);
u32   fs_used_bytes(void);
u8    fs_nent(void);
struct vx_file *fs_ent(u8 i);
int   fs_is_dir(u8 i);

/* path resolution: accepts "NAME", "\\SUB\\NAME", "SUB/NAME", ".", ".." */
int   fs_resolve(const char *path, u8 *out);            /* -> index, -1 fail */
int   fs_dir_index(const char *path, u8 *out);          /* dir, or -1       */
const char *fs_path_of(u8 idx, char *buf, u32 buflen);   /* full path        */

/* file data */
int   fs_read_file(const char *path, void *buf, u32 maxlen, u32 *got);
int   fs_write_file(const char *path, const void *data, u32 len);
int   fs_append_file(const char *path, const void *data, u32 len);
int   fs_delete(const char *path);
int   fs_mkdir(const char *path);
int   fs_rmdir(const char *path);
int   fs_rename(const char *from, const char *to);
int   fs_copy(const char *from, const char *to);
int   fs_exists(const char *path);
int   fs_getc(u8 idx, u32 pos, void *out);   /* one byte, for TYPE */
int   str_cmp_nocase(const char *a, const char *b);
int   fs_read_part(const char *path, u32 off, void *buf, u32 len); /* chunked */
u32   fs_file_size(const char *path);

/* Raw block access for the swap device.  The swap area is just filesystem
 * blocks that no file owns: the shell reserves them with SWAP, the VM writes
 * suspended task pages into them, and SWAP 0 gives them back to the pool.
 * Blocks are addressed by index, not by extent, so a swap page may be spread
 * over any eight free blocks (no contiguity needed). */
int   fs_blk_alloc(void);                            /* index, or -1 */
void  fs_blk_free(int idx);
int   fs_blk_used(int idx);
int   fs_blk_read(int idx, void *buf128);
int   fs_blk_write(int idx, const void *buf128);
int   fs_blk_flush(void);                            /* write the metadata */
struct vx_swaprec *fs_swaprec(void);                 /* the swap reservation record */

#endif /* VX_FS_H */
