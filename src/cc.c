/* cc.c - the on-board C compiler: C source -> VX-32 bytecode image.
 *
 * WHY IT EXISTS: the board has no room for a cross toolchain, and the point
 * of a bytecode VM is that programs stay portable.  So the machine carries
 * its own small C compiler - "CC HELLO.C" produces HELLO.VX, and RUN executes
 * it inside a memory-protected task.
 *
 * CODEGEN SHAPE: every expression is computed into r0, with r1/r2 as scratch.
 * Binary operators push the left operand and pop it back, which is why the
 * code generator can stay a plain recursive descent with no register
 * allocation.  Evaluating an lvalue leaves its ADDRESS in r0 and sets
 * g_lval; the consumer decides whether to load (value) or store (assign).
 * That single rule is what makes `x = 1`, `a[i] = 2`, `p->m = 3` all work
 * without any lookahead tricks.
 *
 * CALLING CONVENTIONS
 *   native (extern) f(a,b):  arguments are moved into r1..r4, SYS <id>,
 *                            result in r0.
 *   C function      f(a,b):  arguments are pushed left to right, so argument
 *                            i lives at [fp + 8 + 4*(n-1-i)] in the callee
 *                            (which is why no argument shuffling is needed).
 */
#include "vx_cc.h"
#include "vx_img.h"
#include "vx_sched.h"
#include "vx_syslib.h"
#include "vx_kern.h"
#include <setjmp.h>

/* C identifiers and keywords are case sensitive (unlike the DOS shell) */
static int cc_ideq(const char *a, const char *b) { return ks_cmp(a, b) == 0; }

/* ------------------------------------------------------------- limits --- */
/* code words that fit in the image buffer behind the header.  This used to be
 * VX_CODE_PAGES * 256 = 1024, which is 48 bytes past the end of g_img: a big
 * program overwrote g_tk and the compiler then reported a nonsense parse error
 * ("expected ) after arguments") instead of "program too large". */
#define CC_MAX_CODE   ((CC_IMG_MAX - IH_WORDS * 4u) / 4u)
#define CC_MAX_RO     352u
#define CC_MAX_DATA   352u
#define CC_MAX_SYMS   12u
#define CC_MAX_PATCH  48u
#define CC_MAX_FUNC   16u
#define CC_MAX_GLOB   10u
#define CC_MAX_LOC    12u
#define CC_MAX_STRUCT 2u
#define CC_MAX_MEMBER 6u
#define CC_MAX_MACRO  8
#define CC_MAX_FIXUP  12
#define CC_MAX_LOOP   3
#define CC_MAX_PDEPTH 8

/* -------------------------------------------------------------- types --- */
enum { CB_INT = 1, CB_CHAR, CB_VOID, CB_STRUCT };

struct ctype { u8 base; u8 ptr; u8 sname; };

struct cvar {
    char name[16];
    struct ctype t;
    u32  off;          /* global: offset in the data segment; local: frame off */
    u8   is_local, is_array;
    u32  count, size;
};

struct cfunc {
    char name[16];
    u32  entry;
    u8   is_native, defined, is_static, nparams, sym;
    struct ctype ret;
};

struct cmember { char name[16]; struct ctype t; u32 off; };
struct cstruct { char name[16]; u8 nmem; u32 size; struct cmember mem[CC_MAX_MEMBER]; };

/* ------------------------------------------------------------- tokens --- */
enum tkind { TK_EOF = 0, TK_NUM, TK_ID, TK_STR, TK_PUNCT };

enum punct {
    P_NONE = 0, P_LP, P_RP, P_LB, P_RB, P_LC, P_RC, P_SEMI, P_COMMA,
    P_ASSIGN, P_PLUS, P_MINUS, P_STAR, P_SLASH, P_PERCENT,
    P_EQ, P_NE, P_LT, P_GT, P_LE, P_GE, P_ANDAND, P_OROR,
    P_AMP, P_PIPE, P_CARET, P_TILDE, P_NOT, P_SHL, P_SHR,
    P_INC, P_DEC, P_ARROW, P_DOT,
    P_PLUSEQ, P_MINUSEQ, P_STAREQ, P_SLASHEQ, P_MODEQ,
    P_ANDEQ, P_OROREQ, P_XOREQ, P_SHLEQ, P_SHREQ
};

struct tok { u8 kind; i32 num; char text[16]; u8 p; };
struct lexstate { u32 pos, line; struct tok tk; };

/* -------------------------------------------------------------- state --- */
static const char *g_src;
static u32 g_len, g_pos, g_line;
static struct tok g_tk;

static u8  g_img[CC_IMG_MAX];
static u8  g_ro[CC_MAX_RO];
static u8  g_data[CC_MAX_DATA];
static char g_syms[CC_MAX_SYMS][VX_SYM_LEN];
static u32 g_patch[CC_MAX_PATCH * 2];

static u32 g_code_words, g_ro_len, g_data_len, g_data_top;
static u32 g_nsyms, g_npatch, g_entry;

static struct cfunc   g_func[CC_MAX_FUNC];
static u32            g_nfunc;
static struct cvar    g_glob[CC_MAX_GLOB];
static u32            g_nglob;
static struct cvar    g_loc[CC_MAX_LOC];
static u32            g_nloc;
static struct cstruct g_struct[CC_MAX_STRUCT];
static u32            g_nstruct;
static char g_macro[CC_MAX_MACRO][16];
static i32  g_macro_val[CC_MAX_MACRO];
static int  g_nmacro;

static int  g_frame, g_failed;
static char g_err[72];
static u32  g_err_line;
static jmp_buf g_jmp;
static int g_pdepth;      /* parenthesis nesting guard (parser recursion) */

static struct { u32 word; char name[16]; } g_fixup[CC_MAX_FIXUP];
static u32 g_nfixup;

static struct loopctx { u32 cont[8]; u32 ncont; u32 brk[12]; u32 nbrk; } g_loop[CC_MAX_LOOP];
static int g_nloop;

/* lvalue bookkeeping: r0 holds an address, not a value */
static int          g_lval;
static struct ctype g_ltype;

#define CODE ((u32 *)(g_img + IH_WORDS * 4u))

/* ------------------------------------------------------------- errors --- */
const char *cc_error(void) { return g_err; }
u32 cc_error_line(void) { return g_err_line; }

static void cc_err(const char *msg)
{
    if (!g_failed) {
        g_failed = 1;
        g_err_line = g_line;
        ks_copy(g_err, msg, sizeof(g_err));
    }
    longjmp(g_jmp, 1);
}

static void cc_err2(const char *msg, const char *what)
{
    if (!g_failed) {
        g_failed = 1;
        g_err_line = g_line;
        ks_copy(g_err, msg, sizeof(g_err));
        ks_cat(g_err, what, sizeof(g_err));
    }
    longjmp(g_jmp, 1);
}

/* ------------------------------------------------------------ emitter --- */
static void emit(u32 op, u32 a, u32 b, u32 c)
{
    if (g_code_words >= CC_MAX_CODE) cc_err("program too large");
    CODE[g_code_words++] = (op & 0xFFu) | ((a & 0xFFu) << 8) |
                           ((b & 0xFFu) << 16) | ((c & 0xFFu) << 24);
}

static u32 emit1(u32 op, u32 a, u32 b, u32 imm)
{
    emit(op, a, b, 0);
    if (g_code_words >= CC_MAX_CODE) cc_err("program too large");
    CODE[g_code_words++] = imm;
    return g_code_words - 2;
}

static void patch_word(u32 word, u32 val)
{
    if (word < CC_MAX_CODE) CODE[word] = val;
}

static u32 emit_jump(u32 op) { return emit1(op, 0, 0, 0) + 1; }

/* -------------------------------------------------------------- lexer --- */
static int is_id0(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
static int is_idc(char c) { return is_id0(c) || (c >= '0' && c <= '9'); }
static int is_dig(char c) { return c >= '0' && c <= '9'; }

static void skip_space(void)
{
    for (;;) {
        while (g_pos < g_len && (g_src[g_pos] == ' ' || g_src[g_pos] == '\t' ||
                                 g_src[g_pos] == '\r' || g_src[g_pos] == '\n')) {
            if (g_src[g_pos] == '\n') g_line++;
            g_pos++;
        }
        if (g_pos + 1 < g_len && g_src[g_pos] == '/' && g_src[g_pos + 1] == '/') {
            while (g_pos < g_len && g_src[g_pos] != '\n') g_pos++;
            continue;
        }
        if (g_pos + 1 < g_len && g_src[g_pos] == '/' && g_src[g_pos + 1] == '*') {
            g_pos += 2;
            while (g_pos + 1 < g_len && !(g_src[g_pos] == '*' && g_src[g_pos + 1] == '/')) {
                if (g_src[g_pos] == '\n') g_line++;
                g_pos++;
            }
            if (g_pos + 1 < g_len) g_pos += 2;
            continue;
        }
        break;
    }
}

static int macro_lookup(const char *name)
{
    int i;
    for (i = 0; i < g_nmacro; i++)
        if (cc_ideq(g_macro[i], name)) return i;
    return -1;
}

/* '#' line: only #define NAME <number> is understood, everything else is
 * ignored - that keeps the language small but writes familiar-looking C. */
static void lex_directive(void)
{
    u32 start = g_pos;
    char line[64];
    u32 n = 0, i;
    while (g_pos < g_len && g_src[g_pos] != '\n') g_pos++;
    for (i = start + 1; i < g_pos && n + 1 < sizeof(line); i++) line[n++] = g_src[i];
    line[n] = 0;
    if (g_pos < g_len) { g_pos++; g_line++; }

    n = 0;
    while (line[n] == ' ' || line[n] == '\t') n++;
    if (ks_starts(&line[n], "define")) {
        char nm[16];
        u32 k = 0;
        const char *p = &line[n] + 6;
        while (*p == ' ' || *p == '\t') p++;
        while (*p && *p != ' ' && *p != '\t' && k + 1 < sizeof(nm)) nm[k++] = *p++;
        nm[k] = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (k && g_nmacro < CC_MAX_MACRO && (*p == '-' || is_dig(*p))) {
            int neg = 0;
            i32 v = 0;
            if (*p == '-') { neg = 1; p++; }
            while (is_dig(*p)) { v = v * 10 + (*p - '0'); p++; }
            ks_copy(g_macro[g_nmacro], nm, sizeof(g_macro[0]));
            g_macro_val[g_nmacro] = neg ? -v : v;
            g_nmacro++;
        }
    }
}

static void next_impl(void)
{
    skip_space();
    while (g_pos < g_len && g_src[g_pos] == '#') { lex_directive(); skip_space(); }

    g_tk.kind = TK_EOF; g_tk.num = 0; g_tk.p = P_NONE; g_tk.text[0] = 0;
    if (g_pos >= g_len) return;

    {
        char c = g_src[g_pos];

        if (is_id0(c)) {
            u32 n = 0;
            while (g_pos < g_len && is_idc(g_src[g_pos])) {
                if (n + 1 < sizeof(g_tk.text)) g_tk.text[n++] = g_src[g_pos];
                g_pos++;
            }
            g_tk.text[n] = 0;
            {
                int m = macro_lookup(g_tk.text);
                if (m >= 0) { g_tk.kind = TK_NUM; g_tk.num = g_macro_val[m]; return; }
            }
            g_tk.kind = TK_ID;
            return;
        }
        if (is_dig(c)) {
            i32 v = 0;
            if (c == '0' && g_pos + 1 < g_len && (g_src[g_pos + 1] == 'x' || g_src[g_pos + 1] == 'X')) {
                g_pos += 2;
                while (g_pos < g_len) {
                    char h = g_src[g_pos];
                    int d;
                    if (is_dig(h)) d = h - '0';
                    else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
                    else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
                    else break;
                    v = v * 16 + d;
                    g_pos++;
                }
            } else {
                while (g_pos < g_len && is_dig(g_src[g_pos])) { v = v * 10 + (g_src[g_pos] - '0'); g_pos++; }
            }
            while (g_pos < g_len && (g_src[g_pos] == 'u' || g_src[g_pos] == 'U' ||
                                     g_src[g_pos] == 'l' || g_src[g_pos] == 'L')) g_pos++;
            g_tk.kind = TK_NUM; g_tk.num = v;
            return;
        }
        if (c == '\'') {
            i32 v = 0;
            g_pos++;
            if (g_pos < g_len) {
                if (g_src[g_pos] == '\\' && g_pos + 1 < g_len) {
                    g_pos++;
                    switch (g_src[g_pos]) {
                    case 'n': v = '\n'; break;
                    case 't': v = '\t'; break;
                    case 'r': v = '\r'; break;
                    case '0': v = 0;    break;
                    default:  v = g_src[g_pos]; break;
                    }
                } else v = (u8)g_src[g_pos];
                g_pos++;
            }
            if (g_pos < g_len && g_src[g_pos] == '\'') g_pos++;
            g_tk.kind = TK_NUM; g_tk.num = v;
            return;
        }
        if (c == '"') {
            u32 start = g_ro_len;
            g_pos++;
            while (g_pos < g_len && g_src[g_pos] != '"') {
                char ch = g_src[g_pos++];
                if (ch == '\\' && g_pos < g_len) {
                    char e = g_src[g_pos++];
                    switch (e) {
                    case 'n': ch = '\n'; break;
                    case 't': ch = '\t'; break;
                    case 'r': ch = '\r'; break;
                    case '0': ch = 0;    break;
                    case '\\': ch = '\\'; break;
                    case '"': ch = '"';  break;
                    default: ch = e; break;
                    }
                }
                if (g_ro_len + 2 >= CC_MAX_RO) cc_err("too much string data");
                g_ro[g_ro_len++] = (u8)ch;
            }
            if (g_pos < g_len) g_pos++;
            if (g_ro_len + 2 >= CC_MAX_RO) cc_err("too much string data");
            g_ro[g_ro_len++] = 0;
            g_tk.kind = TK_STR; g_tk.num = (i32)start;
            return;
        }

        g_pos++;
        switch (c) {
        case '(': g_tk.p = P_LP; break;
        case ')': g_tk.p = P_RP; break;
        case '[': g_tk.p = P_LB; break;
        case ']': g_tk.p = P_RB; break;
        case '{': g_tk.p = P_LC; break;
        case '}': g_tk.p = P_RC; break;
        case ';': g_tk.p = P_SEMI; break;
        case ',': g_tk.p = P_COMMA; break;
        case '~': g_tk.p = P_TILDE; break;
        case '.': g_tk.p = P_DOT; break;
        case '+':
            if (g_pos < g_len && g_src[g_pos] == '+') { g_pos++; g_tk.p = P_INC; }
            else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_PLUSEQ; }
            else g_tk.p = P_PLUS;
            break;
        case '-':
            if (g_pos < g_len && g_src[g_pos] == '-') { g_pos++; g_tk.p = P_DEC; }
            else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_MINUSEQ; }
            else if (g_pos < g_len && g_src[g_pos] == '>') { g_pos++; g_tk.p = P_ARROW; }
            else g_tk.p = P_MINUS;
            break;
        case '*':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_STAREQ; }
            else g_tk.p = P_STAR;
            break;
        case '/':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_SLASHEQ; }
            else g_tk.p = P_SLASH;
            break;
        case '%':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_MODEQ; }
            else g_tk.p = P_PERCENT;
            break;
        case '=':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_EQ; }
            else g_tk.p = P_ASSIGN;
            break;
        case '!':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_NE; }
            else g_tk.p = P_NOT;
            break;
        case '<':
            if (g_pos < g_len && g_src[g_pos] == '<') {
                g_pos++;
                if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_SHLEQ; }
                else g_tk.p = P_SHL;
            } else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_LE; }
            else g_tk.p = P_LT;
            break;
        case '>':
            if (g_pos < g_len && g_src[g_pos] == '>') {
                g_pos++;
                if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_SHREQ; }
                else g_tk.p = P_SHR;
            } else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_GE; }
            else g_tk.p = P_GT;
            break;
        case '&':
            if (g_pos < g_len && g_src[g_pos] == '&') { g_pos++; g_tk.p = P_ANDAND; }
            else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_ANDEQ; }
            else g_tk.p = P_AMP;
            break;
        case '|':
            if (g_pos < g_len && g_src[g_pos] == '|') { g_pos++; g_tk.p = P_OROR; }
            else if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_OROREQ; }
            else g_tk.p = P_PIPE;
            break;
        case '^':
            if (g_pos < g_len && g_src[g_pos] == '=') { g_pos++; g_tk.p = P_XOREQ; }
            else g_tk.p = P_CARET;
            break;
        default: cc_err("stray character in source"); break;
        }
        g_tk.kind = TK_PUNCT;
    }
}

/* token trace, compiled in only with -DCC_DEBUG (host bench) */
static void next(void)
{
    next_impl();
#ifdef CC_DEBUG
    {
        extern int printf(const char *, ...);
        printf("[tok k=%d p=%d num=%d '%s' line=%u]\n", g_tk.kind, g_tk.p, g_tk.num, g_tk.text, g_line);
    }
#endif
}

static int kw(const char *s) { return g_tk.kind == TK_ID && cc_ideq(g_tk.text, s); }
static int punct_is(int p) { return g_tk.kind == TK_PUNCT && g_tk.p == p; }

static void expect(int p, const char *what)
{
    if (!punct_is(p)) cc_err(what);
    next();
}

static int accept(int p)
{
    if (punct_is(p)) { next(); return 1; }
    return 0;
}

static void lex_save(struct lexstate *s) { s->pos = g_pos; s->line = g_line; s->tk = g_tk; }
static void lex_restore(struct lexstate *s) { g_pos = s->pos; g_line = s->line; g_tk = s->tk; }

/* -------------------------------------------------------- type helpers --- */
static struct ctype ty_of(u8 base) { struct ctype t; t.base = base; t.ptr = 0; t.sname = 0; return t; }
static struct ctype ty_int(void)  { return ty_of(CB_INT); }
static struct ctype ty_char(void) { return ty_of(CB_CHAR); }
static struct ctype ty_void(void) { return ty_of(CB_VOID); }

static u32 ty_size(struct ctype t)
{
    if (t.ptr) return 4;
    switch (t.base) {
    case CB_CHAR:   return 1;
    case CB_INT:    return 4;
    case CB_VOID:   return 0;
    case CB_STRUCT: return (t.sname < g_nstruct) ? g_struct[t.sname].size : 0;
    }
    return 4;
}

static struct ctype ty_deref(struct ctype t) { if (t.ptr) t.ptr--; return t; }
static struct ctype ty_ptr(struct ctype t)   { if (t.ptr < 3) t.ptr++; return t; }

/* ------------------------------------------------------ symbol tables --- */
static int find_struct(const char *name)
{
    u32 i;
    for (i = 0; i < g_nstruct; i++) if (cc_ideq(g_struct[i].name, name)) return (int)i;
    return -1;
}

static struct cvar *find_local(const char *name)
{
    u32 i;
    for (i = 0; i < g_nloc; i++) if (cc_ideq(g_loc[i].name, name)) return &g_loc[i];
    return 0;
}

static struct cvar *find_global(const char *name)
{
    u32 i;
    for (i = 0; i < g_nglob; i++) if (cc_ideq(g_glob[i].name, name)) return &g_glob[i];
    return 0;
}

static struct cfunc *find_func(const char *name)
{
    u32 i;
    for (i = 0; i < g_nfunc; i++) if (cc_ideq(g_func[i].name, name)) return &g_func[i];
    return 0;
}

static int find_member(int sname, const char *name)
{
    u32 i;
    if (sname >= (int)g_nstruct) return -1;
    for (i = 0; i < g_struct[sname].nmem; i++)
        if (cc_ideq(g_struct[sname].mem[i].name, name)) return (int)i;
    return -1;
}

static u32 data_alloc(u32 size)
{
    u32 off = g_data_top;
    if (g_data_top + size > CC_MAX_DATA) cc_err("too much global data");
    g_data_top += (size + 3u) & ~3u;
    return off;
}

/* ------------------------------------------------------ load / store ---- */
static void emit_load(struct ctype t)
{
    if (t.ptr) { emit1(OP_LDW, 0, 0, 0); return; }
    switch (t.base) {
    case CB_CHAR:   emit1(OP_LDSB, 0, 0, 0); break;
    case CB_INT:    emit1(OP_LDW, 0, 0, 0);  break;
    case CB_STRUCT: break;                 /* structs stay as addresses */
    default:        emit1(OP_LDW, 0, 0, 0);  break;
    }
}

/* r1 = address, r0 = value */
static void emit_store(struct ctype t)
{
    if (!t.ptr && t.base == CB_CHAR) emit1(OP_STB, 1, 0, 0);
    else                              emit1(OP_STW, 1, 0, 0);
}

/* turn the address in r0 into the value */
static void materialize(void)
{
    if (g_lval) { emit_load(g_ltype); g_lval = 0; }
}

static void var_address(struct cvar *v)
{
    if (v->is_local) {
        if (v->off & 0x80000000u) emit1(OP_LEA, 0, 14, v->off & 0x7FFFFFFFu);
        else                      emit1(OP_LEA, 0, 14, (u32)(-(i32)v->off));
    } else {
        emit1(OP_LDI, 0, 0, VX_DATA_BASE + v->off);
    }
}

/* ============================== expressions ============================== */
static struct ctype full_expr(void);
static struct ctype unary_expr(void);
static void statement(void);

static int assign_op(void)
{
    if (g_tk.kind != TK_PUNCT) return 0;
    switch (g_tk.p) {
    case P_ASSIGN: case P_PLUSEQ: case P_MINUSEQ: case P_STAREQ: case P_SLASHEQ:
    case P_MODEQ: case P_ANDEQ: case P_OROREQ: case P_XOREQ: case P_SHLEQ: case P_SHREQ:
        return 1;
    }
    return 0;
}

static u32 compound_vm_op(int p)
{
    switch (p) {
    case P_PLUSEQ:  return OP_ADD;
    case P_MINUSEQ: return OP_SUB;
    case P_STAREQ:  return OP_MUL;
    case P_SLASHEQ: return OP_DIV;
    case P_MODEQ:   return OP_REM;
    case P_ANDEQ:   return OP_AND;
    case P_OROREQ:  return OP_OR;
    case P_XOREQ:   return OP_XOR;
    case P_SHLEQ:   return OP_SHL;
    case P_SHREQ:   return OP_SAR;
    }
    return OP_ADD;
}

static struct ctype operand_at(int minprec);

/* assignment: address is in r0 (g_lval == 1) */
static struct ctype do_assign(int op)
{
    struct ctype lt = g_ltype;

    if (op != P_ASSIGN && (lt.ptr || lt.base != CB_INT)) {
        /* compound assignment works on words; keep it simple and explicit */
        if (!lt.ptr && lt.base == CB_CHAR) { /* allowed: promote in place */ }
    }
    next();                                     /* consume the operator */

    emit(OP_PUSH, 0, 0, 0);                     /* address */

    if (op == P_ASSIGN) {
        struct ctype rt = full_expr();
        if (!lt.ptr && lt.base == CB_STRUCT) {
            /* struct copy: r0 = source address, [sp] = destination address */
            u32 sz = ty_size(lt), i;
            emit(OP_POP, 1, 0, 0);
            for (i = 0; i + 4 <= sz; i += 4) {
                emit1(OP_LDW, 2, 0, i);
                emit1(OP_STW, 1, 2, i);
            }
            g_lval = 0;
            return lt;
        }
        emit(OP_POP, 1, 0, 0);
        emit_store(lt);
        g_lval = 0;
        (void)rt;
        return lt;
    }

    /* compound: load, combine, store */
    emit1(OP_LDW, 2, 13, 0);                    /* old value from [sp] */
    emit(OP_PUSH, 2, 0, 0);
    {
        struct ctype rt = full_expr();
        u32 esz = 1;
        if (lt.ptr && !rt.ptr) esz = ty_size(ty_deref(lt));
        emit(OP_POP, 1, 0, 0);                  /* old value */
        if (esz > 1) {
            /* scaling for pointer += */
            emit1(OP_MULI, 0, 0, esz);
        }
        emit(compound_vm_op(op), 0, 1, 0);
    }
    emit(OP_POP, 1, 0, 0);                      /* address */
    emit_store(lt);
    g_lval = 0;
    return lt;
}

static int op_prec(void)
{
    if (g_tk.kind != TK_PUNCT) return 0;
    switch (g_tk.p) {
    case P_OROR:   return 1;
    case P_ANDAND: return 2;
    case P_PIPE:   return 3;
    case P_CARET:  return 4;
    case P_AMP:    return 5;
    case P_EQ: case P_NE: return 6;
    case P_LT: case P_GT: case P_LE: case P_GE: return 7;
    case P_SHL: case P_SHR: return 8;
    case P_PLUS: case P_MINUS: return 9;
    case P_STAR: case P_SLASH: case P_PERCENT: return 10;
    }
    return 0;
}

/* continue an operator chain with the left value already in r0 */
static struct ctype binop_continue(int minprec, struct ctype lhs)
{
    for (;;) {
        int prec = op_prec();
        u8 p;
        if (prec <= 0 || prec < minprec) break;   /* 0 means "not an operator" */
        p = g_tk.p;
        next();

        if (p == P_ANDAND || p == P_OROR) {
            /* short circuit:  a && b  -> jump to "false" as soon as a side is 0
             *                 a || b  -> jump to "true"  as soon as a side is 1  */
            u32 j1, j2, jend;
            u32 shortop = (p == P_ANDAND) ? OP_JEQ : OP_JNE;
            u32 resshort = (p == P_ANDAND) ? 0u : 1u;
            emit1(OP_CMPI, 0, 0, 0);
            j1 = emit_jump(shortop);
            {
                struct ctype rt = operand_at(prec + 1);
                (void)rt;
            }
            emit1(OP_CMPI, 0, 0, 0);
            j2 = emit_jump(shortop);
            emit(OP_MOVI, 0, 0, shortop == OP_JEQ ? 1u : 0u);
            jend = emit_jump(OP_JMP);
            patch_word(j1, g_code_words);
            patch_word(j2, g_code_words);
            emit(OP_MOVI, 0, 0, resshort);
            patch_word(jend, g_code_words);
            lhs = ty_int();
            continue;
        }

        emit(OP_PUSH, 0, 0, 0);
        {
            struct ctype rt = operand_at(prec + 1);
            int is_cmp = (p == P_EQ || p == P_NE || p == P_LT || p == P_GT ||
                          p == P_LE || p == P_GE);

            if (p == P_PLUS || p == P_MINUS) {
                u32 esz = 1;
                if (lhs.ptr && !rt.ptr) esz = ty_size(ty_deref(lhs));
                else if (!lhs.ptr && rt.ptr) { esz = ty_size(ty_deref(rt)); }
                if (esz > 1) emit1(OP_MULI, 0, 0, esz);
            }
            emit(OP_POP, 1, 0, 0);

            if (is_cmp) {
                /* r0 = 0; if (!(lhs OP rhs)) goto end; r0 = 1; end: */
                u32 jop = OP_JEQ;
                switch (p) {
                case P_EQ: jop = OP_JNE; break;      /* inverted: skip the "= 1" */
                case P_NE: jop = OP_JEQ; break;
                case P_LT: jop = OP_JGE; break;
                case P_GT: jop = OP_JLE; break;
                case P_LE: jop = OP_JGT; break;
                case P_GE: jop = OP_JLT; break;
                }
                emit(OP_CMP, 1, 0, 0);
                emit(OP_MOVI, 0, 0, 0);
                {
                    u32 j = emit_jump(jop);
                    emit(OP_MOVI, 0, 0, 1);
                    patch_word(j, g_code_words);
                }
                lhs = ty_int();
                continue;
            }

            switch (p) {
            case P_PLUS:   emit(OP_ADD, 0, 1, 0); break;
            case P_MINUS:  emit(OP_SUB, 0, 1, 0); break;
            case P_STAR:   emit(OP_MUL, 0, 1, 0); break;
            case P_SLASH:  emit(OP_DIV, 0, 1, 0); break;
            case P_PERCENT:emit(OP_REM, 0, 1, 0); break;
            case P_AMP:    emit(OP_AND, 0, 1, 0); break;
            case P_PIPE:   emit(OP_OR,  0, 1, 0); break;
            case P_CARET:  emit(OP_XOR, 0, 1, 0); break;
            case P_SHL:    emit(OP_SHL, 0, 1, 0); break;
            case P_SHR:    emit(OP_SAR, 0, 1, 0); break;
            }
            lhs = (p == P_MINUS && lhs.ptr) ? ty_int() : ty_int();
        }
    }
    return lhs;
}

/* one operand (unary level) plus everything that binds tighter than minprec */
static struct ctype operand_at(int minprec)
{
    struct ctype t = unary_expr();
    materialize();
    return binop_continue(minprec, t);
}

static struct ctype full_expr(void)
{
    struct ctype t = unary_expr();
    if (assign_op()) {
        if (!g_lval) cc_err("assignment to a non-lvalue");
        return do_assign(g_tk.p);
    }
    materialize();
    return binop_continue(0, t);
}

/* ---- primary + postfix -------------------------------------------------- */
static struct ctype parse_type(void);

/* native call: arguments end up in r1..r4 */
static struct ctype call_native(struct cfunc *f)
{
    u32 n = 0;
    if (!punct_is(P_RP)) {
        for (;;) {
            full_expr();
            emit(OP_PUSH, 0, 0, 0);
            n++;
            if (!accept(P_COMMA)) break;
        }
    }
    expect(P_RP, "expected ) after arguments");
    if (n > 4) cc_err("too many arguments (max 4)");
    {
        u32 i;
        /* the stack holds arg0 deepest, arg(n-1) on top: pop them into the
         * argument registers from the highest register down */
        for (i = n; i > 0; i--) emit(OP_POP, i, 0, 0);
    }
    emit1(OP_SYS, 0, 0, 0xFFFFFFFFu);
    if (g_npatch >= CC_MAX_PATCH) cc_err("too many library calls");
    g_patch[g_npatch * 2 + 0] = g_code_words - 1;      /* the immediate word */
    g_patch[g_npatch * 2 + 1] = f->sym;
    g_npatch++;
    g_lval = 0;
    return f->ret;
}

/* C call: arguments pushed left to right, callee pops nothing, caller drops */
static struct ctype call_c(struct cfunc *f)
{
    u32 n = 0;
    if (!punct_is(P_RP)) {
        for (;;) {
            full_expr();
            emit(OP_PUSH, 0, 0, 0);
            n++;
            if (!accept(P_COMMA)) break;
        }
    }
    expect(P_RP, "expected ) after arguments");
    if (n > 4) cc_err("too many arguments (max 4)");
    if (f->defined) {
        emit1(OP_CALL, 0, 0, f->entry);
    } else {
        u32 w = emit1(OP_CALL, 0, 0, 0);
        if (g_nfixup >= CC_MAX_FIXUP) cc_err("too many forward calls");
        g_fixup[g_nfixup].word = w + 1;
        ks_copy(g_fixup[g_nfixup].name, f->name, sizeof(g_fixup[0].name));
        g_nfixup++;
    }
    if (n) emit1(OP_ADDI, 13, 13, n * 4);
    g_lval = 0;
    return f->ret;
}

static struct ctype postfix_tail(struct ctype t)
{
    for (;;) {
        if (punct_is(P_LB)) {                       /* a[i] */
            u32 esz;
            struct ctype et;
            next();
            materialize();                          /* base pointer value */
            if (!t.ptr) cc_err("subscript on a non-pointer");
            et = ty_deref(t);
            esz = ty_size(et);
            emit(OP_PUSH, 0, 0, 0);
            full_expr();
            if (esz > 1) emit1(OP_MULI, 0, 0, esz);
            emit(OP_POP, 1, 0, 0);
            emit(OP_ADD, 0, 1, 0);
            expect(P_RB, "expected ]");
            t = et;
            g_lval = 1;
            g_ltype = t;
            continue;
        }
        if (punct_is(P_DOT) || punct_is(P_ARROW)) { /* s.m  /  p->m */
            int arrow = punct_is(P_ARROW);
            int si, mi;
            next();
            if (arrow) {
                materialize();                      /* pointer value */
                if (!t.ptr) cc_err("-> on a non-pointer");
                t = ty_deref(t);
            } else {
                if (!g_lval) cc_err("member access on a non-lvalue");
            }
            if (t.ptr || t.base != CB_STRUCT) cc_err("member access on a non-struct");
            si = t.sname;
            if (g_tk.kind != TK_ID) cc_err("expected a member name");
            mi = find_member(si, g_tk.text);
            if (mi < 0) cc_err2("no such member: ", g_tk.text);
            next();
            if (g_struct[si].mem[mi].off) emit1(OP_ADDI, 0, 0, g_struct[si].mem[mi].off);
            t = g_struct[si].mem[mi].t;
            g_lval = 1;
            g_ltype = t;
            continue;
        }
        if (punct_is(P_INC) || punct_is(P_DEC)) {   /* postfix ++ / -- */
            int dec = punct_is(P_DEC);
            struct ctype lt;
            u32 step;
            next();
            if (!g_lval) cc_err("++ needs a variable");
            lt = g_ltype;
            step = lt.ptr ? ty_size(ty_deref(lt)) : 1;   /* 1 step; pointers scale */
            if (!step) step = 4;
            emit(OP_PUSH, 0, 0, 0);                 /* address */
            emit_load(lt);                          /* r0 = old value */
            emit(OP_MOV, 2, 0, 0);                  /* r2 = old value */
            emit1(dec ? OP_SUBI : OP_ADDI, 0, 0, step);
            emit(OP_POP, 1, 0, 0);                  /* r1 = address */
            emit_store(lt);                         /* store the new value */
            emit(OP_MOV, 0, 2, 0);                  /* the expression is the old one */
            g_lval = 0;
            return lt;
        }
        return t;
    }
}

static struct ctype primary_expr(void)
{
    struct ctype t;

    if (g_tk.kind == TK_NUM) {
        i32 v = g_tk.num;
        next();
        emit1(OP_LDI, 0, 0, (u32)v);
        g_lval = 0;
        return ty_int();
    }
    if (g_tk.kind == TK_STR) {
        u32 off = (u32)g_tk.num;
        next();
        emit1(OP_LDI, 0, 0, VX_RO_BASE + off);
        g_lval = 0;
        return ty_ptr(ty_char());
    }
    if (punct_is(P_LP)) {
        next();
        /* keep the parser's C recursion shallow: the board has 4 KB of stack */
        if (++g_pdepth > CC_MAX_PDEPTH) cc_err("parentheses nested too deeply");
        /* cast?  (int) x   (char) x   (void) x */
        if (g_tk.kind == TK_ID && (cc_ideq(g_tk.text, "int") || cc_ideq(g_tk.text, "char") ||
                                   cc_ideq(g_tk.text, "void"))) {
            struct lexstate st;
            lex_save(&st);
            t = parse_type();
            if (punct_is(P_RP)) {
                struct ctype vt;
                next();
                vt = unary_expr();
                materialize();
                if (!t.ptr && t.base == CB_CHAR) {
                    emit1(OP_ANDI, 0, 0, 0xFFu);        /* truncate */
                    emit1(OP_SHLI, 0, 0, 24);
                    emit1(OP_SARI, 0, 0, 24);           /* sign extend */
                }
                g_lval = 0;
                (void)vt;
                return t;
            }
            lex_restore(&st);
        }
        t = full_expr();
        expect(P_RP, "expected )");
        if (g_pdepth) g_pdepth--;
        return t;
    }
    if (kw("sizeof")) {
        struct ctype tt;
        next();
        if (punct_is(P_LP)) {
            struct lexstate st;
            lex_save(&st);
            if (g_tk.kind == TK_ID && (cc_ideq(g_tk.text, "int") || cc_ideq(g_tk.text, "char") ||
                                       cc_ideq(g_tk.text, "void") || cc_ideq(g_tk.text, "struct"))) {
                next();
                if (kw("struct")) next();
                if (g_tk.kind == TK_ID) next();
                while (punct_is(P_STAR)) next();
                if (punct_is(P_LP)) { while (!punct_is(P_RP) && g_tk.kind != TK_EOF) next(); }
                if (punct_is(P_RP)) {
                    lex_restore(&st);
                    next();
                    tt = parse_type();
                    expect(P_RP, "expected ) after sizeof(type)");
                    emit1(OP_LDI, 0, 0, ty_size(tt));
                    g_lval = 0;
                    return ty_int();
                }
            }
            lex_restore(&st);
            next();
            tt = full_expr();
            expect(P_RP, "expected )");
            emit1(OP_LDI, 0, 0, ty_size(tt));
            g_lval = 0;
            return ty_int();
        }
        tt = unary_expr();
        emit1(OP_LDI, 0, 0, ty_size(tt));
        g_lval = 0;
        return ty_int();
    }
    if (g_tk.kind == TK_ID) {
        char name[16];
        struct cfunc *f;
        struct cvar *v;
        ks_copy(name, g_tk.text, sizeof(name));
        next();

        f = find_func(name);
        if (f && punct_is(P_LP)) {
            next();
            return postfix_tail(f->is_native ? call_native(f) : call_c(f));
        }

        v = find_local(name);
        if (!v) v = find_global(name);
        if (v) {
            var_address(v);
            if (v->is_array) {
                /* an array name is already its address: not an lvalue */
                g_lval = 0;
                return v->t;
            }
            g_lval = 1;
            g_ltype = v->t;
            return v->t;
        }
        if (f) {                                   /* function as a value */
            emit1(OP_LDI, 0, 0, f->entry);
            g_lval = 0;
            return ty_ptr(ty_int());
        }
        /* convenience: a call to a name that was never declared but exists in
         * the native library is bound on the spot, so a program does not need
         * an extern line for every single library function */
        if (punct_is(P_LP) && vx_native_id(name) >= 0) {
            if (g_nfunc >= CC_MAX_FUNC) cc_err("too many functions");
            if (g_nsyms >= CC_MAX_SYMS) cc_err("too many external symbols");
            f = &g_func[g_nfunc++];
            ks_copy(f->name, name, sizeof(f->name));
            f->is_native = 1; f->defined = 1; f->is_static = 0;
            f->nparams = 0; f->ret = ty_int();
            ks_copy(g_syms[g_nsyms], name, VX_SYM_LEN);
            f->sym = (u8)g_nsyms;
            g_nsyms++;
            next();
            return postfix_tail(call_native(f));
        }
        cc_err2("unknown identifier: ", name);
    }
#ifdef CC_DEBUG
    { extern int printf(const char*,...); printf("  !! primary_expr on k=%d p=%d num=%d '%s'\n", g_tk.kind, g_tk.p, g_tk.num, g_tk.text); }
#endif

    return ty_int();
}

static struct ctype unary_expr(void)
{
    if (punct_is(P_MINUS)) {
        next();
        unary_expr();
        materialize();
        emit(OP_NEG, 0, 0, 0);
        g_lval = 0;
        return ty_int();
    }
    if (punct_is(P_PLUS)) { next(); return unary_expr(); }
    if (punct_is(P_NOT)) {
        next();
        unary_expr();
        materialize();
        emit1(OP_CMPI, 0, 0, 0);
        emit(OP_MOVI, 0, 0, 0);
        {
            u32 j = emit_jump(OP_JNE);
            emit(OP_MOVI, 0, 0, 1);
            patch_word(j, g_code_words);
        }
        g_lval = 0;
        return ty_int();
    }
    if (punct_is(P_TILDE)) {
        next();
        unary_expr();
        materialize();
        emit(OP_NOT, 0, 0, 0);
        g_lval = 0;
        return ty_int();
    }
    if (punct_is(P_STAR)) {                        /* dereference */
        struct ctype t;
        next();
        t = unary_expr();
        materialize();
        if (!t.ptr) cc_err("dereference of a non-pointer");
        t = ty_deref(t);
        g_lval = 1;                                /* the pointer IS the address */
        g_ltype = t;
        return t;
    }
    if (punct_is(P_AMP)) {                         /* address of */
        struct ctype t;
        next();
        t = unary_expr();
        if (!g_lval) cc_err("& needs a variable");
        t = ty_ptr(g_ltype);
        g_lval = 0;
        return t;
    }
    if (punct_is(P_INC) || punct_is(P_DEC)) {      /* prefix ++ / -- */
        int dec = punct_is(P_DEC);
        struct ctype t;
        u32 step;
        next();
        t = unary_expr();
        if (!g_lval) cc_err("++ needs a variable");
        step = g_ltype.ptr ? ty_size(ty_deref(g_ltype)) : 1;
        if (!step) step = 4;
        emit(OP_PUSH, 0, 0, 0);                    /* address */
        emit_load(g_ltype);
        emit1(dec ? OP_SUBI : OP_ADDI, 0, 0, step);
        emit(OP_POP, 1, 0, 0);
        emit_store(g_ltype);
        g_lval = 0;
        return t;
    }
    return postfix_tail(primary_expr());
}

/* ================================ parser ================================= */
static void compound(void);

static struct ctype parse_type(void)
{
    struct ctype t = ty_int();

    if (kw("struct")) {
        next();
        if (g_tk.kind != TK_ID) cc_err("expected a struct name");
        {
            int si = find_struct(g_tk.text);
            if (si < 0) cc_err2("unknown struct: ", g_tk.text);
            t = ty_of(CB_STRUCT);
            t.sname = (u8)si;
        }
        next();
    } else if (kw("int"))  { next(); t = ty_int();  }
    else if (kw("char"))   { next(); t = ty_char(); }
    else if (kw("void"))   { next(); t = ty_void(); }
    else cc_err("expected a type");

    while (punct_is(P_STAR)) { next(); t = ty_ptr(t); }
    return t;
}

static void declare_local(struct ctype t, const char *name, u8 is_array, u32 count)
{
    struct cvar *v;
    u32 sz = ty_size(t) * (is_array ? count : 1);
    if (sz == 0) sz = 4;
    if (g_nloc >= CC_MAX_LOC) cc_err("too many local variables");
    v = &g_loc[g_nloc++];
    ks_copy(v->name, name, sizeof(v->name));
    v->t = is_array ? ty_ptr(t) : t;
    v->is_local = 1;
    v->is_array = is_array;
    v->count = count;
    v->size = sz;
    g_frame += (int)((sz + 3u) & ~3u);
    v->off = (u32)g_frame;                     /* distance below fp */
}

static void declare_global(struct ctype t, const char *name, u8 is_array, u32 count)
{
    struct cvar *v;
    u32 sz = ty_size(t) * (is_array ? count : 1);
    if (sz == 0) sz = 4;
    if (g_nglob >= CC_MAX_GLOB) cc_err("too many globals");
    v = &g_glob[g_nglob++];
    ks_copy(v->name, name, sizeof(v->name));
    v->t = is_array ? ty_ptr(t) : t;
    v->is_local = 0;
    v->is_array = is_array;
    v->count = count;
    v->size = sz;
    v->off = data_alloc(sz);
}

static void struct_decl(void)
{
    char name[16];
    struct cstruct *s;
    u32 off = 0;

    next();                                     /* 'struct' */
    if (g_tk.kind != TK_ID) cc_err("expected a struct name");
    if (find_struct(g_tk.text) >= 0) cc_err("struct already defined");
    if (g_nstruct >= CC_MAX_STRUCT) cc_err("too many structs");
    ks_copy(name, g_tk.text, sizeof(name));
    next();
    expect(P_LC, "expected { after struct name");

    s = &g_struct[g_nstruct];
    ks_copy(s->name, name, sizeof(s->name));
    s->nmem = 0;
    while (!punct_is(P_RC)) {
        struct ctype mt = parse_type();
        u32 msz;
        if (g_tk.kind != TK_ID) cc_err("expected a member name");
        msz = ty_size(mt);
        if (msz == 0) msz = 4;
        if (s->nmem >= CC_MAX_MEMBER) cc_err("too many struct members");
        ks_copy(s->mem[s->nmem].name, g_tk.text, sizeof(s->mem[0].name));
        s->mem[s->nmem].t = mt;
        s->mem[s->nmem].off = off;
        next();
        if (punct_is(P_LB)) {                   /* array member */
            u32 n;
            next();
            if (g_tk.kind != TK_NUM) cc_err("expected array size");
            n = (u32)g_tk.num;
            next();
            expect(P_RB, "expected ]");
            s->mem[s->nmem].t = ty_ptr(mt);
            msz *= n;
        }
        off = (off + msz + 3u) & ~3u;
        s->nmem++;
        if (!accept(P_SEMI)) cc_err("expected ; after member");
    }
    next();
    s->size = off;
    g_nstruct++;
}

static void local_decl(void)
{
    struct ctype t = parse_type();
    char name[16];
    if (g_tk.kind != TK_ID) cc_err("expected a name");
    ks_copy(name, g_tk.text, sizeof(name));
    next();
    for (;;) {
        u8 is_array = 0;
        u32 count = 1;
        if (punct_is(P_LB)) {
            next();
            if (g_tk.kind != TK_NUM) cc_err("expected an array size");
            count = (u32)g_tk.num;
            next();
            expect(P_RB, "expected ]");
            is_array = 1;
        }
        declare_local(t, name, is_array, count);
        if (punct_is(P_ASSIGN)) {
            struct cvar *v = find_local(name);
            next();
            if (is_array) {
                if (punct_is(P_LC)) {           /* int a[3] = {1,2,3}; */
                    u32 i = 0;
                    next();
                    while (!punct_is(P_RC)) {
                        if (i >= v->count) cc_err("too many initialisers");
                        var_address(v);
                        emit1(OP_ADDI, 0, 0, i * ty_size(t));
                        emit(OP_PUSH, 0, 0, 0);
                        full_expr();
                        emit(OP_POP, 1, 0, 0);
                        emit_store(t);
                        i++;
                        if (!accept(P_COMMA)) break;
                    }
                    expect(P_RC, "expected }");
                } else cc_err("arrays need { } initialisers");
            } else {
                var_address(v);
                emit(OP_PUSH, 0, 0, 0);
                full_expr();
                emit(OP_POP, 1, 0, 0);
                g_lval = 0;
                g_ltype = t;
                emit_store(t);
            }
            g_lval = 0;
        }
        if (accept(P_COMMA)) {
            if (g_tk.kind != TK_ID) cc_err("expected a name");
            ks_copy(name, g_tk.text, sizeof(name));
            next();
            continue;
        }
        break;
    }
    expect(P_SEMI, "expected ; after declaration");
    g_lval = 0;
}

static void statement(void)
{
#ifdef CC_DEBUG
    { extern int printf(const char*,...); printf("  <stmt k=%d p=%d num=%d '%s'>\n", g_tk.kind, g_tk.p, g_tk.num, g_tk.text); }
#endif
    if (punct_is(P_LC)) { compound(); return; }

    if (kw("if")) {
        u32 jelse, jend = 0;
        next();
        expect(P_LP, "expected ( after if");
        full_expr();
        expect(P_RP, "expected )");
        emit1(OP_CMPI, 0, 0, 0);
        jelse = emit_jump(OP_JEQ);
        g_lval = 0;
        statement();
        if (kw("else")) {
            jend = emit_jump(OP_JMP);
            patch_word(jelse, g_code_words);
            next();
            statement();
            patch_word(jend, g_code_words);
        } else {
            patch_word(jelse, g_code_words);
        }
        return;
    }

    if (kw("while")) {
        u32 top, jexit;
        struct loopctx *lc;
        next();
        expect(P_LP, "expected ( after while");
        if (g_nloop >= CC_MAX_LOOP) cc_err("loops nested too deeply");
        lc = &g_loop[g_nloop++];
        lc->ncont = 0; lc->nbrk = 0;
        top = g_code_words;
        full_expr();
        expect(P_RP, "expected )");
        emit1(OP_CMPI, 0, 0, 0);
        jexit = emit_jump(OP_JEQ);
        g_lval = 0;
        statement();
        emit1(OP_JMP, 0, 0, top);
        patch_word(jexit, g_code_words);
        {
            u32 i;
            for (i = 0; i < lc->ncont; i++) patch_word(lc->cont[i], top);
            for (i = 0; i < lc->nbrk; i++) patch_word(lc->brk[i], g_code_words);
        }
        g_nloop--;
        return;
    }

    if (kw("for")) {
        u32 top, jexit = 0, jstep, jbody;
        struct loopctx *lc;
        next();
        expect(P_LP, "expected ( after for");
        if (g_nloop >= CC_MAX_LOOP) cc_err("loops nested too deeply");
        lc = &g_loop[g_nloop++];
        lc->ncont = 0; lc->nbrk = 0;

        if (!punct_is(P_SEMI)) { full_expr(); g_lval = 0; }
        expect(P_SEMI, "expected ; in for");
        top = g_code_words;
        if (!punct_is(P_SEMI)) {
            full_expr();
            emit1(OP_CMPI, 0, 0, 0);
            jexit = emit_jump(OP_JEQ);
            g_lval = 0;
        }
        expect(P_SEMI, "expected ; in for");
        /* jump over the increment for the first iteration */
        jbody = emit_jump(OP_JMP);
        jstep = g_code_words;
        if (!punct_is(P_RP)) { full_expr(); g_lval = 0; }
        expect(P_RP, "expected )");
        emit1(OP_JMP, 0, 0, top);
        patch_word(jbody, g_code_words);
        statement();
        emit1(OP_JMP, 0, 0, jstep);
        if (jexit) patch_word(jexit, g_code_words);
        {
            u32 i;
            for (i = 0; i < lc->ncont; i++) patch_word(lc->cont[i], jstep);
            for (i = 0; i < lc->nbrk; i++) patch_word(lc->brk[i], g_code_words);
        }
        g_nloop--;
        return;
    }

    if (kw("return")) {
        next();
        if (!punct_is(P_SEMI)) { full_expr(); g_lval = 0; }
        expect(P_SEMI, "expected ; after return");
        emit(OP_MOV, 13, 14, 0);
        emit(OP_POP, 14, 0, 0);
        emit(OP_POP, 15, 0, 0);
        emit(OP_RET, 0, 0, 0);
        return;
    }

    if (kw("break") || kw("continue")) {
        int is_break = kw("break");
        u32 j;
        next();
        expect(P_SEMI, "expected ;");
        if (g_nloop == 0) cc_err(is_break ? "break outside a loop" : "continue outside a loop");
        j = emit_jump(OP_JMP);
        if (is_break) {
            if (g_loop[g_nloop - 1].nbrk >= 12) cc_err("too many breaks");
            g_loop[g_nloop - 1].brk[g_loop[g_nloop - 1].nbrk++] = j;
        } else {
            if (g_loop[g_nloop - 1].ncont >= 8) cc_err("too many continues");
            g_loop[g_nloop - 1].cont[g_loop[g_nloop - 1].ncont++] = j;
        }
        return;
    }

    /* local declaration?  "int x;" / "char b[8];" / "struct S s;" / "int *p;" */
    if (kw("int") || kw("char") || kw("void") || kw("struct")) {
        struct lexstate st;
        int is_struct = kw("struct");
        lex_save(&st);
        next();                                       /* the type keyword */
        if (is_struct && g_tk.kind == TK_ID) next();   /* the struct name  */
        while (punct_is(P_STAR)) next();               /* pointer stars    */
        if (g_tk.kind == TK_ID) next();                /* the variable     */
        if (punct_is(P_SEMI) || punct_is(P_ASSIGN) || punct_is(P_LB) || punct_is(P_COMMA)) {
            lex_restore(&st);
            local_decl();
            return;
        }
        lex_restore(&st);
    }

    if (punct_is(P_SEMI)) { next(); return; }

    full_expr();
    g_lval = 0;
    expect(P_SEMI, "expected ;");
}

static void compound(void)
{
    expect(P_LC, "expected {");
    while (!punct_is(P_RC)) {
        if (g_tk.kind == TK_EOF) cc_err("unexpected end of source");
        statement();
    }
    next();
}

/* ====================== top level declarations =========================== */
static void function_def(struct ctype ret, const char *name, u8 is_static)
{
    struct cfunc *f;
    char pname[4][16];
    struct ctype ptype[4];
    u32 nparams = 0, pi;

    if (!punct_is(P_LP)) cc_err("expected ( in function definition");
    next();
    if (!punct_is(P_RP)) {
        for (;;) {
            struct ctype pt;
            if (kw("void")) { next(); break; }
            pt = parse_type();
            if (g_tk.kind != TK_ID) cc_err("expected a parameter name");
            if (nparams < 4) {
                ks_copy(pname[nparams], g_tk.text, sizeof(pname[0]));
                ptype[nparams] = pt;
            }
            nparams++;
            next();
            if (!accept(P_COMMA)) break;
        }
    }
    expect(P_RP, "expected )");
    if (nparams > 4) cc_err("too many parameters (max 4)");

    f = find_func(name);
    if (!f) {
        if (g_nfunc >= CC_MAX_FUNC) cc_err("too many functions");
        f = &g_func[g_nfunc++];
        ks_copy(f->name, name, sizeof(f->name));
        f->is_native = 0; f->defined = 0; f->is_static = 0; f->nparams = 0;
        f->ret = ret; f->entry = 0; f->sym = 0;
    }
    if (f->defined) cc_err("function defined twice");
    f->is_native  = 0;
    f->defined    = 1;
    f->is_static  = is_static;
    f->ret        = ret;
    f->nparams    = (u8)nparams;
    f->entry      = g_code_words;

    /* prologue */
    emit(OP_PUSH, 15, 0, 0);                   /* save lr */
    emit(OP_PUSH, 14, 0, 0);                   /* save fp */
    emit(OP_MOV,  14, 13, 0);                  /* fp = sp */
    {
        u32 framesz_word = emit1(OP_SUBI, 13, 13, 0) + 1;

        g_nloc = 0;
        g_frame = 0;
        for (pi = 0; pi < nparams; pi++) {
            struct cvar *v;
            if (g_nloc >= CC_MAX_LOC) cc_err("too many parameters");
            v = &g_loc[g_nloc++];
            ks_copy(v->name, pname[pi], sizeof(v->name));
            v->t = ptype[pi];
            v->is_local = 1;
            v->is_array = 0;
            v->count = 1;
            v->size = 4;
            /* argument pi lives at fp + 8 + 4*(nparams-1-pi) */
            v->off = 0x80000000u | (8u + (nparams - 1u - pi) * 4u);
        }
        compound();

        emit(OP_MOV, 13, 14, 0);
        emit(OP_POP, 14, 0, 0);
        emit(OP_POP, 15, 0, 0);
        emit(OP_RET, 0, 0, 0);
        patch_word(framesz_word, (u32)g_frame);
    }
    if (cc_ideq(name, "main")) g_entry = f->entry;
}

static void global_var(struct ctype t, const char *name)
{
    for (;;) {
        u8 is_array = 0;
        u32 count = 1;
        if (punct_is(P_LB)) {
            next();
            if (g_tk.kind != TK_NUM) cc_err("expected an array size");
            count = (u32)g_tk.num;
            next();
            expect(P_RB, "expected ]");
            is_array = 1;
        }
        declare_global(t, name, is_array, count);
        if (punct_is(P_ASSIGN)) {
            struct cvar *gv = find_global(name);
            next();
            if (g_tk.kind == TK_NUM) {
                i32 v = g_tk.num;
                u32 off = gv->off;
                next();
                if (!gv->is_array && !gv->t.ptr && gv->t.base == CB_CHAR) {
                    g_data[off] = (u8)v;
                    if (off + 1 > g_data_len) g_data_len = off + 1;
                } else {
                    g_data[off + 0] = (u8)((u32)v      );
                    g_data[off + 1] = (u8)((u32)v >>  8);
                    g_data[off + 2] = (u8)((u32)v >> 16);
                    g_data[off + 3] = (u8)((u32)v >> 24);
                    if (off + 4 > g_data_len) g_data_len = off + 4;
                }
            } else cc_err("globals only take numeric initialisers");
        }
        if (accept(P_COMMA)) {
            if (g_tk.kind != TK_ID) cc_err("expected a name");
            next();
            continue;
        }
        break;
    }
    expect(P_SEMI, "expected ;");
}

static void external_decl(void)
{
    u8 is_extern = 0, is_static = 0;
    struct ctype t;
    char name[16];

    for (;;) {
        if (kw("extern"))      { is_extern = 1; next(); }
        else if (kw("static")) { is_static = 1; next(); }
        else break;
    }

    if (kw("struct")) {
        struct lexstate st;
        lex_save(&st);
        next();
        if (g_tk.kind == TK_ID) {
            next();
            if (punct_is(P_LC)) { lex_restore(&st); struct_decl(); accept(P_SEMI); return; }
        }
        lex_restore(&st);
    }

    t = parse_type();
    if (g_tk.kind != TK_ID) cc_err("expected a name");
    ks_copy(name, g_tk.text, sizeof(name));
    next();

    if (punct_is(P_LP)) {
        if (is_extern) {
            /* extern declaration: bind the name to a native library slot */
            struct cfunc *f;
            u32 nparams = 0;
            next();
            if (!punct_is(P_RP)) {
                for (;;) {
                    if (kw("void")) { next(); break; }
                    (void)parse_type();
                    if (g_tk.kind != TK_ID) cc_err("expected a parameter name");
                    nparams++;
                    next();
                    if (!accept(P_COMMA)) break;
                }
            }
            expect(P_RP, "expected )");
            expect(P_SEMI, "expected ; after extern declaration");
            if (nparams > 4) cc_err("too many parameters (max 4)");
            f = find_func(name);
            if (f && f->is_native) return;            /* already declared */
            if (g_nsyms >= CC_MAX_SYMS) cc_err("too many external symbols");
            if (!f) {
                if (g_nfunc >= CC_MAX_FUNC) cc_err("too many functions");
                f = &g_func[g_nfunc++];
                ks_copy(f->name, name, sizeof(f->name));
            }
            f->is_native = 1;
            f->defined   = 1;
            f->is_static = 0;
            f->nparams   = (u8)nparams;
            f->ret       = t;
            ks_copy(g_syms[g_nsyms], name, VX_SYM_LEN);
            f->sym = (u8)g_nsyms;
            g_nsyms++;
            return;
        }
        /* prototype or definition */
        {
            struct lexstate st;
            lex_save(&st);
            /* scan the parameter list to find out whether a body follows */
            u32 depth = 0;
            next();
            while (g_tk.kind != TK_EOF) {
                if (punct_is(P_LP)) depth++;
                else if (punct_is(P_RP)) { if (depth == 0) { next(); break; } depth--; }
                next();
            }
            if (punct_is(P_SEMI)) {
                /* prototype: register the signature */
                struct cfunc *f = find_func(name);
                lex_restore(&st);
                if (!f) {
                    if (g_nfunc >= CC_MAX_FUNC) cc_err("too many functions");
                    f = &g_func[g_nfunc++];
                    ks_copy(f->name, name, sizeof(f->name));
                    f->is_native = 0; f->defined = 0; f->is_static = is_static;
                    f->nparams = 0; f->sym = 0;
                }
                f->ret = t;
                /* skip to the ';' */
                next();
                while (!punct_is(P_SEMI) && g_tk.kind != TK_EOF) next();
                expect(P_SEMI, "expected ;");
                return;
            }
            lex_restore(&st);
            function_def(t, name, is_static);
            return;
        }
    }

    global_var(t, name);
}

/* -------------------------------------------------------------- finish --- */
static int resolve_all(void)
{
    u32 i;
    for (i = 0; i < g_nfixup; i++) {
        struct cfunc *f = find_func(g_fixup[i].name);
        if (!f || !f->defined) {
            if (!g_failed) {
                g_failed = 1;
                ks_copy(g_err, "undefined function: ", sizeof(g_err));
                ks_cat(g_err, g_fixup[i].name, sizeof(g_err));
            }
            return -1;
        }
        patch_word(g_fixup[i].word, f->entry);
    }
    return 0;
}

static int cc_compile_ex(const char *src, u32 len, void *out, u32 outlen, int as_module)
{
    u32 *h;
    u32 total, off, i, nexp;

    g_src = src; g_len = len; g_pos = 0; g_line = 1;
    g_code_words = g_ro_len = g_data_len = g_data_top = 0;
    g_nsyms = g_npatch = 0;
    g_nfunc = g_nglob = g_nloc = g_nstruct = 0;
    g_nmacro = 0; g_frame = 0; g_failed = 0; g_nfixup = 0; g_nloop = 0; g_pdepth = 0;
    g_entry = 0; g_lval = 0;
    g_err[0] = 0; g_err_line = 1;
    for (i = 0; i < CC_MAX_DATA; i++) g_data[i] = 0;
    for (i = 0; i < IH_WORDS * 4u; i++) g_img[i] = 0;

    if (setjmp(g_jmp) != 0) return -1;          /* longjmp from cc_err */

    next();
    while (g_tk.kind != TK_EOF) external_decl();

    if (g_entry == 0 && find_func("main") == 0) {
        if (!as_module) {
            g_failed = 1;
            ks_copy(g_err, "no main() in source", sizeof(g_err));
            return -1;
        }
        /* a module may have no main(): the first exported function is its entry */
        g_entry = 0;
    }
    if (resolve_all() != 0) return -1;
    if (g_code_words == 0) {
        g_failed = 1;
        ks_copy(g_err, "empty program", sizeof(g_err));
        return -1;
    }

    /* ---- assemble the image ---- */
    h = (u32 *)g_img;
    h[IH_MAGIC]      = VX_IMG_MAGIC;
    h[IH_VERSION]    = VX_IMG_VERSION;
    h[IH_ENTRY]      = g_entry;
    h[IH_CODE_WORDS] = g_code_words;
    h[IH_RO_LEN]     = g_ro_len;
    h[IH_DATA_LEN]   = g_data_len;
    h[IH_BSS_LEN]    = g_data_top > g_data_len ? g_data_top - g_data_len : 0;
    h[IH_STACK_LEN]  = VX_STACK_PAGES * VX_PAGE_SIZE;
    h[IH_NSYMS]      = g_nsyms;
    h[IH_NPATCH]     = g_npatch;
    /* export table: every non-static, non-native function of a module */
    nexp = 0;
    if (as_module) {
        for (i = 0; i < g_nfunc; i++) {
            struct cfunc *f = &g_func[i];
            if (!f->defined || f->is_native || f->is_static) continue;
            if (cc_ideq(f->name, "main")) continue;
            nexp++;
        }
    }
    h[IH_NEXPORTS]   = nexp;
    h[IH_FLAGS]      = as_module ? VX_IMG_F_MODULE : 0;

    /* the header + code + tables must all fit in g_img before anything is
     * copied into it (the copy below is unchecked, so check here) */
    {
        u32 need = IH_WORDS * 4u + g_code_words * 4u
                 + IMG_PAD4(g_ro_len) + IMG_PAD4(g_data_len)
                 + g_nsyms * VX_SYM_LEN + g_npatch * 8u
                 + (as_module ? nexp * VX_EXPORT_SIZE : 0u);
#ifdef CC_DEBUG
        {
            extern int printf(const char *, ...);
            printf("[image need=%u: code=%u words ro=%u data=%u syms=%u patch=%u]\n",
                   need, g_code_words, g_ro_len, g_data_len, g_nsyms, g_npatch);
        }
#endif
        if (need > CC_IMG_MAX) {
            g_failed = 1;
            ks_copy(g_err, "image too large: ", sizeof(g_err));
            ks_cat(g_err, "shorten the program (fewer calls, less text)", sizeof(g_err));
            return -1;
        }
    }

    off = IH_WORDS * 4u + g_code_words * 4u;
    for (i = 0; i < g_ro_len; i++) g_img[off + i] = g_ro[i];
    off += IMG_PAD4(g_ro_len);
    for (i = 0; i < g_data_len; i++) g_img[off + i] = g_data[i];
    off += IMG_PAD4(g_data_len);
    for (i = 0; i < g_nsyms * VX_SYM_LEN; i++) g_img[off + i] = ((const u8 *)g_syms)[i];
    off += g_nsyms * VX_SYM_LEN;
    for (i = 0; i < g_npatch * 2u; i++) {
        u32 v = g_patch[i];
        g_img[off + 0] = (u8)(v      );
        g_img[off + 1] = (u8)(v >>  8);
        g_img[off + 2] = (u8)(v >> 16);
        g_img[off + 3] = (u8)(v >> 24);
        off += 4;
    }
    if (nexp) {
        u32 k = 0;
        for (i = 0; i < g_nfunc && k < nexp; i++) {
            struct cfunc *f = &g_func[i];
            u32 j, nl;
            if (!f->defined || f->is_native || f->is_static) continue;
            if (cc_ideq(f->name, "main")) continue;
            if (off + VX_EXPORT_SIZE > CC_IMG_MAX) break;
            nl = ks_len(f->name);
            for (j = 0; j < VX_SYM_LEN; j++)
                g_img[off + j] = (j < nl) ? (u8)f->name[j] : 0;
            g_img[off + VX_SYM_LEN + 0] = (u8)(f->entry      );
            g_img[off + VX_SYM_LEN + 1] = (u8)(f->entry >>  8);
            g_img[off + VX_SYM_LEN + 2] = (u8)(f->entry >> 16);
            g_img[off + VX_SYM_LEN + 3] = (u8)(f->entry >> 24);
            g_img[off + VX_SYM_LEN + 4] = f->nparams;
            g_img[off + VX_SYM_LEN + 5] = 0;
            g_img[off + VX_SYM_LEN + 6] = 0;
            g_img[off + VX_SYM_LEN + 7] = 0;
            off += VX_EXPORT_SIZE;
            k++;
        }
    }
    total = off;

    if (total > outlen) {
        g_failed = 1;
        ks_copy(g_err, "image does not fit in the output buffer", sizeof(g_err));
        return -1;
    }
    for (i = 0; i < total; i++) ((u8 *)out)[i] = g_img[i];
    return (int)total;
}

int cc_compile(const char *src, u32 len, void *out, u32 outlen)
{
    return cc_compile_ex(src, len, out, outlen, 0);
}

int cc_compile_module(const char *src, u32 len, void *out, u32 outlen)
{
    return cc_compile_ex(src, len, out, outlen, 1);
}

u8  *cc_scratch(void)      { return g_img; }
u32  cc_scratch_size(void) { return CC_IMG_MAX; }
