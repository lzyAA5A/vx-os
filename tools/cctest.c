/* cctest.c - host bench for the on-board C compiler.
 *
 *   cctest <file.c> [out.vx]     compile and report
 *   cctest -r <file.c>           compile AND run the image in the VM
 *
 * It links the very same cc.c / vm.c / sched.c / syslib.c the board runs, so
 * a program that works here works on the UNO R4.
 */
#include "vx.h"
#include "vx_cc.h"
#include "vx_kern.h"
#include "vx_fs.h"
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_img.h"
#include "vx_ext.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#  include <io.h>
#  include <fcntl.h>
#endif

static char g_src[65536];

static int op_has_imm(u8 op)
{
    switch (op) {
    case OP_LDI: case OP_LEA:
    case OP_ADDI: case OP_SUBI: case OP_MULI: case OP_DIVI: case OP_REMI:
    case OP_ANDI: case OP_ORI: case OP_XORI: case OP_SHLI: case OP_SHRI: case OP_SARI:
    case OP_CMPI: case OP_JMP: case OP_JEQ: case OP_JNE: case OP_JLT: case OP_JLE:
    case OP_JGT: case OP_JGE: case OP_JAE: case OP_JBE: case OP_JA: case OP_JB:
    case OP_CALL:
    case OP_LDW: case OP_LDH: case OP_LDB: case OP_LDSH: case OP_LDSB:
    case OP_STW: case OP_STH: case OP_STB:
    case OP_SYS:
        return 1;
    }
    return 0;
}

static void dump_image(const u8 *blob, u32 len)
{
    struct vx_img im;
    u32 i;
    if (vx_img_parse(blob, len, &im) != 0) { printf("bad image\n"); return; }
    printf("--- code: %u words, entry %u, ro %u, data %u, bss %u, syms %u, patch %u, exports %u ---\n",
           im.code_words, im.entry, im.ro_len, im.data_len, im.bss_len, im.nsyms, im.npatch, im.nexports);
    for (i = 0; i < im.code_words; i++) {
        u32 w = im.code[i];
        u8 op = (u8)(w & 0xFF);
        printf("%4u: %08X  %-6s a=%-3u b=%-3u c=%-3u", i, w, vx_op_name(op),
               (w >> 8) & 0xFF, (w >> 16) & 0xFF, (w >> 24) & 0xFF);
        if (op_has_imm(op) && i + 1 < im.code_words) {
            printf("  imm=%d (0x%X)", (int)im.code[i + 1], im.code[i + 1]);
            i++;
        }
        printf("\n");
    }
    for (i = 0; i < im.nsyms; i++)
        printf("  sym %u: %.20s\n", i, im.syms + i * VX_SYM_LEN);
}

int main(int argc, char **argv)
{
    int i, run = 0, len, as_module = 0, rc = 0, dis = 0;
    const char *file = 0, *outfile = 0;
    FILE *f;
    size_t n;

#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);      /* keep \r\n exactly as emitted */
#endif

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-r")) run = 1;
        else if (!strcmp(argv[i], "-d")) dis = 1;
        else if (!strcmp(argv[i], "-m")) as_module = 1;
        else if (!file) file = argv[i];
        else outfile = argv[i];
    }
    if (!file) { printf("usage: cctest [-r] [-m] <file.c> [out.vx]\n"); return 2; }

    f = fopen(file, "rb");
    if (!f) { printf("cannot open %s\n", file); return 2; }
    n = fread(g_src, 1, sizeof(g_src) - 1, f);
    fclose(f);
    g_src[n] = 0;

    fs_init();
    sched_init();
    vx_syslib_init();
    ext_init();

    len = as_module ? cc_compile_module(g_src, (u32)n, cc_scratch(), cc_scratch_size())
                    : cc_compile(g_src, (u32)n, cc_scratch(), cc_scratch_size());
    if (len < 0) {
        printf("COMPILE ERROR (line %u): %s\n", cc_error_line(), cc_error());
        /* show the offending line */
        {
            u32 line = 1, pos = 0;
            while (pos < n && line < cc_error_line()) { if (g_src[pos++] == '\n') line++; }
            {
                u32 e = pos;
                while (e < n && g_src[e] != '\n') e++;
                printf("  %u: %.*s\n", cc_error_line(), (int)(e - pos), g_src + pos);
            }
        }
        return 1;
    }
    printf("compiled: %d bytes\n", len);
    if (dis) dump_image(cc_scratch(), (u32)len);

    if (outfile) {
        FILE *o = fopen(outfile, "wb");
        if (o) { fwrite(cc_scratch(), 1, (size_t)len, o); fclose(o); printf("wrote %s\n", outfile); }
    }

    if (as_module) {
        int e;
        {
            /* show the export table before installing: it is what other
             * programs can call, so a missing name must be visible here */
            struct vx_module *m = ext_find("TESTMOD");
            (void)m;
        }
        e = ext_install("TESTMOD", cc_scratch(), (u32)len);
        printf("module install: %s\n", e == 0 ? "ok" : ext_error());
        {
            struct vx_module *m = ext_find("TESTMOD");
            u32 k;
            if (m) {
                printf("exports (%u):", (unsigned)m->nfunc);
                for (k = 0; k < m->nfunc; k++) printf(" %s", m->func[k].name);
                printf("\n");
            }
        }
        if (e != 0) rc = 1;
    } else if (run) {
        int pid = sched_spawn("test", cc_scratch(), (u32)len, 0);
        if (pid < 0) { printf("spawn failed: %d\n", pid); return 1; }
        for (i = 0; i < 200000; i++) {
            struct vx_proc *p = sched_get(pid);
            if (!p || p->state == PS_ZOMBIE || p->state == PS_FREE) break;
            sched_step();
        }
        {
            struct vx_proc *p = sched_get(pid);
            if (p && p->state != PS_ZOMBIE && p->state != PS_FREE) {
                printf("TIMEOUT: task still running (pc=0x%08X)\n", p->vm.pc);
                rc = 1;
            } else {
                printf("program finished, exit code %d\n", p ? p->exit_code : -1);
            }
        }
    }
    return rc;
}
