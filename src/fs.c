/* fs.c - filesystem: metadata in RAM, data blocks in the backing store.
 *
 * Design notes (why it looks like this):
 *   - 8.3 upper-case names, one flat entry table with a parent index: that is
 *     how DOS directories behave from the user's point of view ("CD ..",
 *     "DIR", no inodes, no permissions) at a fraction of the code.
 *   - files are single extents (first + nblocks): with only 24 blocks there
 *     is nothing a real allocator would buy, and it keeps the loader simple.
 *   - data blocks are never cached in RAM: they go straight to the platform
 *     store, which is what keeps the filesystem at 1 KB of SRAM.
 */
#include "vx_fs.h"

static struct vx_fsmeta g_m;
static u32 g_mtime;                 /* fake clock for DIR timestamps */

#define FS_MAGIC 0x56584654u        /* "SFXV" + 1: layout version */

static int is_dir(u8 idx);

static u8 upch(u8 c) { return (c >= 'a' && c <= 'z') ? (u8)(c - 32) : c; }

int str_cmp_nocase(const char *a, const char *b);

static int name_eq(const char *a, const char *b)
{
    while (*a && *b) {
        if (upch((u8)*a) != upch((u8)*b)) return 0;
        a++; b++;
    }
    return *a == 0 && *b == 0;
}

static void name_copy(char *dst, const char *src, u32 max)
{
    u32 i = 0;
    while (src[i] && i + 1 < max && src[i] != '.' ) { dst[i] = (char)upch((u8)src[i]); i++; }
    /* keep the extension (DOS 8.3: 8 name chars + '.' + 3 ext chars) */
    while (src[i] == '.' && i + 1 < max) {
        u32 ext = 0;
        dst[i++] = '.';
        while (src[i] && src[i] != '.' && ext < 3 && i + 1 < max) { dst[i] = (char)upch((u8)src[i]); i++; ext++; }
        /* skip rest of an over-long extension */
        while (src[i] && src[i] != '.') i++;
    }
    dst[i] = 0;
}

/* ------------------------------------------------------------ block pool -- */
/* VX_NBLOCK is 56 (7 KB of the 8 KB data flash), so the bitmap is 64 bits and
 * lives in the metadata as two words. */
static int blk_used(u32 i)
{
    return (i < VX_NBLOCK) && ((g_m.bitmap[i >> 5] >> (i & 31)) & 1u);
}
static void blk_set(u32 i)   { if (i < VX_NBLOCK) g_m.bitmap[i >> 5] |=  (u32)(1u << (i & 31)); }
static void blk_clear(u32 i) { if (i < VX_NBLOCK) g_m.bitmap[i >> 5] &= ~(u32)(1u << (i & 31)); }

static int block_alloc(u32 n)
{
    u32 i, run = 0, start = 0;
    if (n == 0) return 0;
    if (n > VX_NBLOCK) return -1;
    for (i = 0; i < VX_NBLOCK; i++) {
        if (blk_used(i)) { run = 0; start = i + 1; continue; }
        if (++run == n) return (int)start;
    }
    return -1;
}

static void block_free(u8 first, u8 n)
{
    u32 i;
    for (i = 0; i < n; i++) blk_clear((u32)first + i);
}

static int data_read(u8 first, u32 off, void *buf, u32 len)
{
    return port_store_read(FS_DATA_OFF + (u32)first * VX_BLOCK + off, buf, len);
}

static int data_write(u8 first, u32 off, const void *buf, u32 len)
{
    return port_store_write(FS_DATA_OFF + (u32)first * VX_BLOCK + off, buf, len);
}

u32 fs_used_bytes(void)
{
    u32 i, n = 0;
    for (i = 0; i < VX_NBLOCK; i++) if (blk_used(i)) n++;
    return n * VX_BLOCK;
}

u32 fs_free_bytes(void) { return VX_NBLOCK * VX_BLOCK - fs_used_bytes(); }
u8  fs_nent(void) { return g_m.nent; }
struct vx_file *fs_ent(u8 i) { return (i < g_m.nent) ? &g_m.ent[i] : 0; }
int fs_is_dir(u8 i) { return (i < g_m.nent) && (g_m.ent[i].attr & FS_ATTR_DIR); }

/* --------------------------------------------------------------- format --- */
void fs_format(void)
{
    u32 i;
    u8 zero[VX_BLOCK];
    for (i = 0; i < VX_BLOCK; i++) zero[i] = 0;

    for (i = 0; i < sizeof(g_m); i++) ((u8 *)&g_m)[i] = 0;
    g_m.magic  = FS_MAGIC;
    g_m.bitmap[0] = 0; g_m.bitmap[1] = 0;
    g_m.nent   = 0;
    g_m.swap.pages = 0;
    for (i = 0; i < sizeof(g_m.swap.blk); i++) g_m.swap.blk[i] = 0xFF;

    /* one demo program so a fresh machine is not empty:  RUN HELLO.C  */
    {
        static const char hello[] =
            "/* VX-OS demo: console + pin 13 + sleep.  RUN HELLO.C */\n"
            "extern void con_write(char *s);\n"
            "extern void con_writeint(int n);\n"
            "extern void con_writeln();\n"
            "extern int  gpio_mode(int pin, int mode);\n"
            "extern int  gpio_write(int pin, int val);\n"
            "extern void sleep_ms(int ms);\n"
            "\n"
            "int main()\n"
            "{\n"
            "    int i;\n"
            "    con_write(\"hello from the 32-bit VM\\n\");\n"
            "    gpio_mode(13, 1);\n"
            "    for (i = 0; i < 6; i = i + 1) {\n"
            "        gpio_write(13, i % 2);\n"
            "        con_writeint(i);\n"
            "        con_write(\" \");\n"
            "        sleep_ms(150);\n"
            "    }\n"
            "    con_writeln();\n"
            "    return 0;\n"
            "}\n";
        fs_write_file("HELLO.C", hello, (u32)(sizeof(hello) - 1));
    }
    for (i = 0; i < VX_NBLOCK; i++) {
        if (blk_used(i)) continue;              /* never touch a block in use */
        data_write((u8)i, 0, zero, 1);
    }
    fs_flush();
}

void fs_init(void)
{
    if (port_store_read(0, &g_m, sizeof(g_m)) != 0 ||
        g_m.magic != FS_MAGIC || g_m.nent > VX_MAX_ENT) {
        fs_format();
    }
    g_mtime = 0;
}

int fs_flush(void)
{
    return port_store_write(0, &g_m, sizeof(g_m));
}

/* ---------------------------------------------------------- path helpers -- */
static int dir_lookup(u8 dir, const char *name, u8 *out)
{
    u8 i;
    for (i = 0; i < g_m.nent; i++) {
        u8 parent = g_m.ent[i].parent;
        int in_dir = (dir == FS_ROOT) ? (parent == FS_ROOT) : (parent == dir);
        if (!in_dir) continue;
        if (name_eq(g_m.ent[i].name, name)) { if (out) *out = i; return 0; }
    }
    return -1;
}

/* Walk a path from the root.  Returns 0 and the entry index, or -1. */
int fs_resolve(const char *path, u8 *out)
{
    char seg[VX_NAME_LEN];
    u8 cur = FS_ROOT;
    u8 idx;
    int is_root = 1;

    if (!path || !*path) return -1;
    while (*path == '\\' || *path == '/') path++;
    if (!*path) { if (out) *out = FS_ROOT; return 0; }        /* "\" is the root */

    while (*path) {
        u32 n = 0;
        while (*path && *path != '\\' && *path != '/' && n + 1 < VX_NAME_LEN)
            seg[n++] = *path++;
        seg[n] = 0;
        while (*path == '\\' || *path == '/') path++;

        if (name_eq(seg, ".")) { /* current dir */ }
        else if (name_eq(seg, "..")) {
            if (cur != FS_ROOT) cur = g_m.ent[cur].parent;
        } else {
            if (dir_lookup(cur, seg, &idx) != 0) return -1;
            if (!is_dir(idx) && *path) return -1;   /* only dirs can be walked into */
            cur = idx;
        }
        is_root = 0;
    }
    if (out) *out = cur;
    return is_root ? -1 : 0;
}

int fs_dir_index(const char *path, u8 *out)
{
    u8 idx;
    if (!path || !*path) { *out = FS_ROOT; return 0; }
    if (fs_resolve(path, &idx) != 0) return -1;
    if (idx != FS_ROOT && !is_dir(idx)) return -1;
    *out = idx;
    return 0;
}

static int is_dir(u8 idx)
{
    return (idx == FS_ROOT) || ((g_m.ent[idx].attr & FS_ATTR_DIR) != 0);
}

const char *fs_path_of(u8 idx, char *buf, u32 buflen)
{
    char tmp[VX_MAX_ENT / 4][VX_NAME_LEN];
    int depth = 0, i;
    u32 pos = 0;
    u8 cur = idx;

    while (cur != FS_ROOT && cur < g_m.nent && depth < (int)(VX_MAX_ENT / 4)) {
        u32 k;
        for (k = 0; k < VX_NAME_LEN; k++) tmp[depth][k] = g_m.ent[cur].name[k];
        depth++;
        cur = g_m.ent[cur].parent;
    }
    buf[0] = 0;
    for (i = depth - 1; i >= 0; i--) {
        u32 k;
        for (k = 0; tmp[i][k] && pos + 1 < buflen; k++) buf[pos++] = tmp[i][k];
        if (pos + 1 < buflen) buf[pos++] = '\\';
    }
    buf[pos] = 0;
    return buf;
}

/* split "DIR\NAME" into the directory index and the leaf name */
static int split_path(const char *path, u8 *dir, char *leaf)
{
    const char *p = path, *last = 0;
    u32 n = 0;
    while (*p) { if (*p == '\\' || *p == '/') last = p; p++; }
    if (last) {
        u32 dl = (u32)(last - path);
        char dbuf[48];
        if (dl >= sizeof(dbuf)) return -1;
        for (n = 0; n < dl; n++) dbuf[n] = path[n];
        dbuf[dl] = 0;
        if (fs_dir_index(dbuf, dir) != 0) return -1;
        n = 0;
        while (last[1 + n] && n + 1 < VX_NAME_LEN) { leaf[n] = last[1 + n]; n++; }
        leaf[n] = 0;
    } else {
        *dir = FS_ROOT;
        n = 0;
        while (path[n] && n + 1 < VX_NAME_LEN) { leaf[n] = path[n]; n++; }
        leaf[n] = 0;
    }
    return leaf[0] ? 0 : -1;
}

/* ------------------------------------------------------------- entries ---- */
static int ent_alloc(const char *leaf, u8 dir, u8 attr)
{
    u8 i;
    if (g_m.nent >= VX_MAX_ENT) return -1;
    i = g_m.nent;
    {
        u32 k;
        for (k = 0; k < VX_NAME_LEN; k++) g_m.ent[i].name[k] = 0;
    }
    name_copy(g_m.ent[i].name, leaf, VX_NAME_LEN);
    g_m.ent[i].attr    = attr;
    g_m.ent[i].parent  = dir;
    g_m.ent[i].size    = 0;
    g_m.ent[i].first   = 0;
    g_m.ent[i].nblocks = 0;
    g_m.ent[i].mtime   = (u16)(g_mtime++);
    g_m.nent++;
    return i;
}

/* ---------------------------------------------------------------- files --- */
int fs_read_file(const char *path, void *buf, u32 maxlen, u32 *got)
{
    u8 idx;
    u32 len;
    if (fs_resolve(path, &idx) != 0) return -1;
    if (is_dir(idx)) return -1;
    len = g_m.ent[idx].size;
    if (len > maxlen) len = maxlen;
    if (len && data_read(g_m.ent[idx].first, 0, buf, len) != 0) return -1;
    if (got) *got = len;
    return 0;
}

int fs_write_file(const char *path, const void *data, u32 len)
{
    u8 dir, idx = 0;
    char leaf[VX_NAME_LEN];
    u32 nb;

    if (split_path(path, &dir, leaf) != 0) return -1;
    if (dir_lookup(dir, leaf, &idx) == 0 && is_dir(idx)) return -1;

    nb = (len + VX_BLOCK - 1) / VX_BLOCK;
    if (nb > VX_NBLOCK) return -1;

    if (idx) {                       /* overwrite: release the old extent */
        block_free(g_m.ent[idx].first, g_m.ent[idx].nblocks);
        g_m.ent[idx].first = 0; g_m.ent[idx].nblocks = 0; g_m.ent[idx].size = 0;
    } else {
        int ni = ent_alloc(leaf, dir, FS_ATTR_FILE);
        if (ni < 0) return -1;
        idx = (u8)ni;
    }
    if (nb) {
        int b = block_alloc(nb);
        if (b < 0) return -1;
        g_m.ent[idx].first   = (u8)b;
        g_m.ent[idx].nblocks = (u8)nb;
            {
            u32 k;
            for (k = 0; k < nb; k++) blk_set((u32)b + k);
        }
        if (data_write((u8)b, 0, data, len) != 0) return -1;
    }
    g_m.ent[idx].size  = (u16)len;
    g_m.ent[idx].mtime = (u16)(g_mtime++);
    fs_flush();
    return 0;
}

/* Append without any staging buffer: the extent grows in place while the blocks
 * right after it are free (the common case).  Blocks are contiguous, so a write
 * that crosses a block boundary is just one store write. */
int fs_append_file(const char *path, const void *data, u32 len)
{
    u8 idx, first, have;
    u32 old, need, k;

    if (fs_resolve(path, &idx) != 0 || is_dir(idx))
        return fs_write_file(path, data, len);        /* create it */

    old   = g_m.ent[idx].size;
    first = g_m.ent[idx].first;
    have  = g_m.ent[idx].nblocks;
    need  = (old + len + VX_BLOCK - 1) / VX_BLOCK;
    if (need > VX_NBLOCK) return -1;

    if (need > have) {
        if (first == 0) {                            /* empty file: fresh extent */
            int b = block_alloc(need);
            if (b < 0) return -1;
            first = (u8)b;
            g_m.ent[idx].first = first;
        } else {
            for (k = have; k < need; k++) {
                if (first + k >= VX_NBLOCK) return -1;
                if (blk_used((u32)first + k)) return -1;   /* neighbour taken */
            }
        }
        for (k = have; k < need; k++) blk_set((u32)first + k);
        g_m.ent[idx].nblocks = (u8)need;
    }
    if (data_write(first, old, data, len) != 0) return -1;
    g_m.ent[idx].size  = (u16)(old + len);
    g_m.ent[idx].mtime = (u16)(g_mtime++);
    return fs_flush();
}

int fs_delete(const char *path)
{
    u8 idx;
    char dbuf[48];
    if (fs_resolve(path, &idx) != 0) return -1;
    if (is_dir(idx)) {
        u8 i;
        for (i = 0; i < g_m.nent; i++)
            if (g_m.ent[i].parent == idx) return -1;   /* not empty */
        if (idx == FS_ROOT) return -1;
    } else {
        block_free(g_m.ent[idx].first, g_m.ent[idx].nblocks);
    }
    /* remove the entry and fix up every parent/child index that pointed past it */
    {
        u8 i;
        for (i = idx; i + 1 < g_m.nent; i++) g_m.ent[i] = g_m.ent[i + 1];
        g_m.nent--;
        for (i = 0; i < g_m.nent; i++) {
            if (g_m.ent[i].parent == idx) g_m.ent[i].parent = FS_ROOT;
            else if (g_m.ent[i].parent > idx && g_m.ent[i].parent != FS_ROOT)
                g_m.ent[i].parent--;
        }
    }
    fs_flush();
    (void)dbuf;
    return 0;
}

int fs_mkdir(const char *path)
{
    u8 dir, idx = 0;
    char leaf[VX_NAME_LEN];
    if (split_path(path, &dir, leaf) != 0) return -1;
    if (dir_lookup(dir, leaf, &idx) == 0) return -1;
    if (ent_alloc(leaf, dir, FS_ATTR_DIR) < 0) return -1;
    fs_flush();
    return 0;
}

int fs_rmdir(const char *path) { return fs_delete(path); }

int fs_rename(const char *from, const char *to)
{
    u8 fi, ti;
    u8 dir;
    char leaf[VX_NAME_LEN];
    if (fs_resolve(from, &fi) != 0) return -1;
    if (split_path(to, &dir, leaf) != 0) return -1;
    if (dir_lookup(dir, leaf, &ti) == 0) return -1;
    if (dir != FS_ROOT && !is_dir(dir)) return -1;
    name_copy(g_m.ent[fi].name, leaf, VX_NAME_LEN);
    g_m.ent[fi].parent = dir;
    fs_flush();
    return 0;
}

/* Copy in 64-byte chunks: no staging buffer, so this costs 64 bytes of stack
 * instead of 3 KB of SRAM. */
int fs_copy(const char *from, const char *to)
{
    u8 chunk[64];
    u8 idx;
    u32 off, size;

    if (fs_resolve(from, &idx) != 0) return -1;
    if (is_dir(idx)) return -1;
    fs_delete(to);
    size = g_m.ent[idx].size;                        /* re-resolve after the delete */
    if (fs_resolve(from, &idx) != 0) return -1;
    for (off = 0; off < size; ) {
        u32 got = size - off;
        if (got > sizeof(chunk)) got = sizeof(chunk);
        if (fs_read_part(from, off, chunk, got) < 0) return -1;
        if (fs_append_file(to, chunk, got) != 0) return -1;
        off += got;
    }
    return 0;
}

int fs_exists(const char *path)
{
    u8 idx;
    if (!path || !*path) return 0;
    if (!str_cmp_nocase(path, "\\")) return 1;
    return fs_resolve(path, &idx) == 0;
}

int fs_getc(u8 idx, u32 pos, void *out)
{
    u8 b;
    if (idx >= g_m.nent || pos >= g_m.ent[idx].size) return -1;
    if (data_read(g_m.ent[idx].first, pos, &b, 1) != 0) return -1;
    *(u8 *)out = b;
    return 0;
}

/* Read a chunk without loading the whole file (used by the VM I/O natives,
 * which stream into the task's virtual memory 128 bytes at a time). */
int fs_read_part(const char *path, u32 off, void *buf, u32 len)
{
    u8 idx;
    u32 avail;
    if (fs_resolve(path, &idx) != 0) return -1;
    if (is_dir(idx)) return -1;
    if (off >= g_m.ent[idx].size) return 0;
    avail = g_m.ent[idx].size - off;
    if (len > avail) len = avail;
    if (len == 0) return 0;
    if (data_read(g_m.ent[idx].first, off, buf, len) != 0) return -1;
    return (int)len;
}

u32 fs_file_size(const char *path)
{
    u8 idx;
    if (fs_resolve(path, &idx) != 0) return 0;
    if (is_dir(idx)) return 0;
    return g_m.ent[idx].size;
}

/* tiny case-insensitive compare used above (kept local to avoid a header) */
int str_cmp_nocase(const char *a, const char *b)
{
    while (*a && *b) {
        if (upch((u8)*a) != upch((u8)*b)) return upch((u8)*a) - upch((u8)*b);
        a++; b++;
    }
    return upch((u8)*a) - upch((u8)*b);
}

/* ------------------------------------------------- raw blocks (swap) ------ */
/* The swap device borrows filesystem blocks: they are marked used so no file
 * can take them, but they belong to no extent, so DIR never lists them. */
int fs_blk_alloc(void)
{
    u32 i;
    for (i = 0; i < VX_NBLOCK; i++) {
        if (!blk_used(i)) { blk_set(i); return (int)i; }
    }
    return -1;
}

void fs_blk_free(int idx)
{
    blk_clear((u32)idx);
}

int fs_blk_used(int idx)
{
    return blk_used((u32)idx);
}

int fs_blk_read(int idx, void *buf128)
{
    if (idx < 0 || idx >= (int)VX_NBLOCK) return -1;
    return data_read((u8)idx, 0, buf128, VX_BLOCK);
}

int fs_blk_write(int idx, const void *buf128)
{
    if (idx < 0 || idx >= (int)VX_NBLOCK) return -1;
    return data_write((u8)idx, 0, buf128, VX_BLOCK);
}

int fs_blk_flush(void)
{
    return fs_flush();
}

struct vx_swaprec *fs_swaprec(void)
{
    return &g_m.swap;
}
