/*
 * jit.c — Cm7 to x86-64 machine code.
 *
 * A function's checked body (a tree of Code nodes) becomes one machine-code
 * function with the same signature as a statement runner,
 *     int body(Code *self, Ctx *x)
 * so it simply replaces the body's runner: nothing else changes.
 *
 * Nodes it knows (numbers, locals, maths, comparisons, conditions, loops,
 * engine calls with common signatures ...) become instructions. Any other
 * node becomes a call to that node's own interpreter function, which works
 * because x->fp is the frame both use. So every program runs, and coverage
 * grows node by node; results are bit-identical to the interpreter (same
 * IEEE double operations, in the same order).
 *
 * Registers: rbx = frame, r14 = Ctx, xmm8..15 and r8..r11 hold temporaries
 * (spilled to the frame around calls). Stage 1: no register allocation for
 * locals yet; instructions read and write the frame directly.
 */
#define _GNU_SOURCE
#include "run.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <sys/mman.h>

/* CM7_JIT_STATS=1: which nodes still go to the interpreter, per function */
static int stats_on = -1;
static void note_fallback(Func *f, void *fn, const char *what)
{
    if (stats_on < 0) { const char *s = getenv("CM7_JIT_STATS"); stats_on = s && s[0] == '1'; }
    if (!stats_on) return;
    Dl_info info;
    const char *name = dladdr(fn, &info) && info.dli_sname ? info.dli_sname : "?";
    fprintf(stderr, "jit %s(): %s %s\n", f->name, what, name);
}

#if defined(__x86_64__) && !defined(_WIN32)

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
#define FP RBX
#define CX R14

typedef struct { int at; int target; } Fix;          /* rel32 at `at` jumps to label `target` */

typedef struct {
    unsigned char *b;
    int n, cap;
    int *labels;
    int nlabels, caplabels;
    Fix *fix;
    int nfix, capfix;
    /* constants: rip-relative, 16 bytes each */
    uint64_t (*pool)[2];
    int npool, cappool;
    struct { int at; int idx; } *pfix;
    int npfix, cappfix;
    /* temporaries */
    unsigned gp_used, xmm_used;   /* bit i: r8+i / xmm8+i in use */
    int scratch;                  /* frame offset of the spill area */
    int nscratch;
    /* loops: where break / continue go */
    int brk[64], cont[64];
    int nloop;
    int epilogue;                 /* label */
    int callslots;                /* frame offset: per nesting level, the new frame and the old sp */
    int calldepth;
    bool ok;
    Func *f;
} J;

/* ---- bytes --------------------------------------------------------- */

static void put(J *j, int byte)
{
    if (j->n == j->cap) {
        j->cap = j->cap ? j->cap * 2 : 4096;
        j->b = realloc(j->b, (size_t)j->cap);
        if (!j->b) abort();
    }
    j->b[j->n++] = (unsigned char)byte;
}
static void put32(J *j, uint32_t v) { for (int i = 0; i < 4; i++) put(j, (int)((v >> (8 * i)) & 0xff)); }
static void put64(J *j, uint64_t v) { for (int i = 0; i < 8; i++) put(j, (int)((v >> (8 * i)) & 0xff)); }

static int new_label(J *j)
{
    if (j->nlabels == j->caplabels) {
        j->caplabels = j->caplabels ? j->caplabels * 2 : 64;
        j->labels = realloc(j->labels, (size_t)j->caplabels * sizeof *j->labels);
    }
    j->labels[j->nlabels] = -1;
    return j->nlabels++;
}
static void bind(J *j, int l) { j->labels[l] = j->n; }

static void rel32_to(J *j, int label)
{
    if (j->nfix == j->capfix) {
        j->capfix = j->capfix ? j->capfix * 2 : 64;
        j->fix = realloc(j->fix, (size_t)j->capfix * sizeof *j->fix);
    }
    j->fix[j->nfix++] = (Fix){ j->n, label };
    put32(j, 0);
}

/* ---- encoding ------------------------------------------------------ */

static void rex(J *j, int w, int r, int x, int b, bool force)
{
    int v = 0x40 | (w ? 8 : 0) | ((r & 8) ? 4 : 0) | ((x & 8) ? 2 : 0) | ((b & 8) ? 1 : 0);
    if (v != 0x40 || force) put(j, v);
}

/* modrm for [base + disp32] (base never rsp/r12 here) */
static void mem(J *j, int reg, int base, int32_t disp)
{
    put(j, 0x80 | ((reg & 7) << 3) | (base & 7));
    put32(j, (uint32_t)disp);
}
static void modrr(J *j, int reg, int rm) { put(j, 0xC0 | ((reg & 7) << 3) | (rm & 7)); }

/* rip-relative constant */
static int pool_add(J *j, uint64_t lo, uint64_t hi)
{
    for (int i = 0; i < j->npool; i++) if (j->pool[i][0] == lo && j->pool[i][1] == hi) return i;
    if (j->npool == j->cappool) {
        j->cappool = j->cappool ? j->cappool * 2 : 32;
        j->pool = realloc(j->pool, (size_t)j->cappool * sizeof *j->pool);
    }
    j->pool[j->npool][0] = lo;
    j->pool[j->npool][1] = hi;
    return j->npool++;
}
static void rip_ref(J *j, int reg, int idx)
{
    put(j, ((reg & 7) << 3) | 5);
    if (j->npfix == j->cappfix) {
        j->cappfix = j->cappfix ? j->cappfix * 2 : 64;
        j->pfix = realloc(j->pfix, (size_t)j->cappfix * sizeof *j->pfix);
    }
    j->pfix[j->npfix].at = j->n;
    j->pfix[j->npfix++].idx = idx;
    put32(j, 0);
}

/* SSE: prefix (F2/F3/66), [rex], 0F op */
static void sse_rr(J *j, int pre, int op, int r, int rm, int w)
{
    if (pre) put(j, pre);
    rex(j, w, r, 0, rm, false);
    put(j, 0x0F); put(j, op);
    modrr(j, r, rm);
}
static void sse_rm(J *j, int pre, int op, int r, int base, int32_t disp, int w)
{
    if (pre) put(j, pre);
    rex(j, w, r, 0, base, false);
    put(j, 0x0F); put(j, op);
    mem(j, r, base, disp);
}
static void sse_rip(J *j, int pre, int op, int r, int idx)
{
    if (pre) put(j, pre);
    rex(j, 0, r, 0, 0, false);
    put(j, 0x0F); put(j, op);
    rip_ref(j, r, idx);
}

static void mov_ri(J *j, int r, uint64_t v)          /* mov r64, imm64 */
{
    rex(j, 1, 0, 0, r, false);
    put(j, 0xB8 + (r & 7));
    put64(j, v);
}
static void op_rr(J *j, int op, int dst, int src)    /* add/sub/and/or/xor/cmp/mov r64, r64 (op = 01 29 21 09 31 39 89) */
{
    rex(j, 1, src, 0, dst, false);
    put(j, op);
    modrr(j, src, dst);
}
static void load_rm(J *j, int dst, int base, int32_t disp)   /* mov r64, [base+disp] */
{
    rex(j, 1, dst, 0, base, false);
    put(j, 0x8B);
    mem(j, dst, base, disp);
}
static void store_mr(J *j, int base, int32_t disp, int src)  /* mov [base+disp], r64 */
{
    rex(j, 1, src, 0, base, false);
    put(j, 0x89);
    mem(j, src, base, disp);
}
static void call_abs(J *j, void *fn)
{
    mov_ri(j, RAX, (uint64_t)(uintptr_t)fn);
    put(j, 0xFF); put(j, 0xD0);                      /* call rax */
}
static void jcc(J *j, int cc, int label) { put(j, 0x0F); put(j, 0x80 + cc); rel32_to(j, label); }
static void jmp(J *j, int label) { put(j, 0xE9); rel32_to(j, label); }

enum { CC_O = 0, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_P = 0xA, CC_NP = 0xB,
       CC_L = 0xC, CC_GE = 0xD, CC_LE = 0xE, CC_G = 0xF };

static void setcc(J *j, int cc, int r)                  /* setcc r8; movzx r32, r8 */
{
    rex(j, 0, 0, 0, r, true);
    put(j, 0x0F); put(j, 0x90 + cc); modrr(j, 0, r);
    rex(j, 0, r, 0, r, true);
    put(j, 0x0F); put(j, 0xB6); modrr(j, r, r);
}

/* ---- temporaries --------------------------------------------------- */

static int alloc_x(J *j)
{
    for (int i = 0; i < 8; i++) if (!(j->xmm_used & (1u << i))) { j->xmm_used |= 1u << i; return 8 + i; }
    j->ok = false;
    return 8;
}
static int alloc_g(J *j)
{
    for (int i = 0; i < 4; i++) if (!(j->gp_used & (1u << i))) { j->gp_used |= 1u << i; return R8 + i; }
    j->ok = false;
    return R8;
}
static void free_x(J *j, int r) { j->xmm_used &= ~(1u << (r - 8)); }
static void free_g(J *j, int r) { j->gp_used &= ~(1u << (r - R8)); }

/* save / restore live temporaries around a call (except `keep` ones) */
static void spill(J *j, unsigned gp_keep, unsigned x_keep, bool save)
{
    int slot = 0;
    for (int i = 0; i < 4; i++) {
        if ((j->gp_used & (1u << i)) && !(gp_keep & (1u << i))) {
            int32_t d = j->scratch + 8 * slot++;
            if (save) store_mr(j, FP, d, R8 + i); else load_rm(j, R8 + i, FP, d);
        }
    }
    for (int i = 0; i < 8; i++) {
        if ((j->xmm_used & (1u << i)) && !(x_keep & (1u << i))) {
            int32_t d = j->scratch + 8 * slot++;
            sse_rm(j, 0xF2, save ? 0x11 : 0x10, 8 + i, FP, d, 0);
        }
    }
    if (slot > j->nscratch) j->nscratch = slot;
    if (slot > 32) j->ok = false;              /* (the spill area holds 32) */
}

/* ---- loads and stores by type -------------------------------------- */

static void load_int(J *j, int r, Type *t, int base, int32_t disp)
{
    switch (type_unconst(t)->k) {
    case T_BOOL: case T_U8: case T_NOTE:
        rex(j, 0, r, 0, base, false); put(j, 0x0F); put(j, 0xB6); mem(j, r, base, disp); break;   /* movzx */
    case T_I8:
        rex(j, 1, r, 0, base, false); put(j, 0x0F); put(j, 0xBE); mem(j, r, base, disp); break;   /* movsx */
    case T_U16:
        rex(j, 0, r, 0, base, false); put(j, 0x0F); put(j, 0xB7); mem(j, r, base, disp); break;
    case T_I16:
        rex(j, 1, r, 0, base, false); put(j, 0x0F); put(j, 0xBF); mem(j, r, base, disp); break;
    case T_I32: case T_ENUM:
        rex(j, 1, r, 0, base, false); put(j, 0x63); mem(j, r, base, disp); break;                 /* movsxd */
    case T_U32:
        rex(j, 0, r, 0, base, false); put(j, 0x8B); mem(j, r, base, disp); break;                 /* mov r32 */
    default:
        load_rm(j, r, base, disp); break;
    }
}

static void store_int(J *j, Type *t, int base, int32_t disp, int r)
{
    switch (type_unconst(t)->k) {
    case T_BOOL:
        /* normalise to 0/1 */
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);               /* test r, r */
        setcc(j, CC_NE, r);
        /* fall through to a byte store */
        /* FALLTHROUGH */
    case T_U8: case T_I8: case T_NOTE:
        rex(j, 0, r, 0, base, true); put(j, 0x88); mem(j, r, base, disp); break;
    case T_U16: case T_I16:
        put(j, 0x66); rex(j, 0, r, 0, base, false); put(j, 0x89); mem(j, r, base, disp); break;
    case T_I32: case T_U32: case T_ENUM:
        rex(j, 0, r, 0, base, false); put(j, 0x89); mem(j, r, base, disp); break;
    default:
        store_mr(j, base, disp, r); break;
    }
}

/* make r hold a value of integer kind k (wrap like the interpreter) */
static void wrap(J *j, int r, TypeKind k)
{
    switch (k) {
    case T_BOOL: rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r); setcc(j, CC_NE, r); break;
    case T_I8:  rex(j, 1, r, 0, r, true); put(j, 0x0F); put(j, 0xBE); modrr(j, r, r); break;
    case T_U8: case T_NOTE: rex(j, 0, r, 0, r, true); put(j, 0x0F); put(j, 0xB6); modrr(j, r, r); break;
    case T_I16: rex(j, 1, r, 0, r, false); put(j, 0x0F); put(j, 0xBF); modrr(j, r, r); break;
    case T_U16: rex(j, 0, r, 0, r, false); put(j, 0x0F); put(j, 0xB7); modrr(j, r, r); break;
    case T_I32: case T_ENUM: rex(j, 1, r, 0, r, false); put(j, 0x63); modrr(j, r, r); break;
    case T_U32: rex(j, 0, r, 0, r, false); put(j, 0x89); modrr(j, r, r); break;   /* mov r32, r32 */
    default: break;
    }
}

/* ---- expressions ---------------------------------------------------- */

static int gen_f(J *j, Code *c);
static int gen_i(J *j, Code *c);
static void fail_stub(J *j, int line, int code, int skip_label);

static void lea(J *j, int r, int base, int32_t disp) { rex(j, 1, r, 0, base, false); put(j, 0x8D); mem(j, r, base, disp); }
static void add_imm(J *j, int r, int32_t v) { rex(j, 1, 0, 0, r, false); put(j, 0x81); modrr(j, 0, r); put32(j, (uint32_t)v); }
static void test_rr(J *j, int r) { rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r); }

/* can the JIT compute this place's address? */
static bool addr_ok(Code *c)
{
    AddrFn a = c->ad;
    if (a == ad_local || a == ad_global || a == ad_keep) return true;
    if (a == ad_vmember) return c->a && c->a->ev == ev_lload_ptr;
    if (a == ad_member) return c->a && addr_ok(c->a);
    if (a == ad_lindex || a == ad_gindex) return true;
    if (a == ad_index) return c->a && addr_ok(c->a);
    return false;
}

/* bounds check: 0 <= i < len (unsigned compare), else the interpreter's message */
static void bounds(J *j, int i, int64_t len, int line)
{
    int ok = new_label(j);
    mov_ri(j, RAX, (uint64_t)len);
    op_rr(j, 0x39, i, RAX);                                /* cmp i, len */
    jcc(j, CC_B, ok);
    op_rr(j, 0x89, RCX, i);
    mov_ri(j, R8, (uint64_t)len);
    fail_stub(j, line, 4, ok);
    bind(j, ok);
}

/* the place's address, in a new temporary */
static int gen_addr(J *j, Code *c)
{
    AddrFn a = c->ad;
    int r;
    if (a == ad_local) { r = alloc_g(j); lea(j, r, FP, (int32_t)c->off); return r; }
    if (a == ad_global) { r = alloc_g(j); mov_ri(j, r, (uint64_t)(uintptr_t)c->p); return r; }
    if (a == ad_keep || a == ad_vmember) {
        r = alloc_g(j);
        load_rm(j, r, FP, a == ad_keep ? (int32_t)c->off2 : (int32_t)c->a->off);
        int ok = new_label(j);
        test_rr(j, r);
        jcc(j, CC_NE, ok);
        fail_stub(j, c->line, a == ad_keep ? 3 : 2, ok);
        bind(j, ok);
        if (c->off) add_imm(j, r, (int32_t)c->off);
        return r;
    }
    if (a == ad_member) {
        r = gen_addr(j, c->a);
        if (c->off) add_imm(j, r, (int32_t)c->off);
        return r;
    }
    if (a == ad_lindex || a == ad_gindex || a == ad_index) {
        int64_t len = a == ad_index ? c->a->t->len : c->k.i;
        int base = a == ad_index ? gen_addr(j, c->a) : -1;
        int i = gen_i(j, c->b);
        bounds(j, i, len, c->line);
        if (a == ad_lindex) { r = alloc_g(j); lea(j, r, FP, (int32_t)c->off2); }
        else if (a == ad_gindex) { r = alloc_g(j); mov_ri(j, r, (uint64_t)(uintptr_t)c->p); }
        else r = base;
        rex(j, 1, i, 0, i, false); put(j, 0x69); modrr(j, i, i); put32(j, (uint32_t)c->off);   /* imul i, i, size */
        op_rr(j, 0x01, r, i);
        free_g(j, i);
        return r;
    }
    j->ok = false;
    return alloc_g(j);
}

static bool is_floaty(Code *c) { return c->t && type_is_float(c->t); }

/* a node the JIT doesn't know: call its own interpreter function */
static int gen_fallback(J *j, Code *c, bool want_float)
{
    note_fallback(j->f, (void *)c->ev, "expr");
    spill(j, 0, 0, true);
    mov_ri(j, RDI, (uint64_t)(uintptr_t)c);
    op_rr(j, 0x89, RSI, CX);                               /* mov rsi, r14 */
    call_abs(j, (void *)c->ev);
    spill(j, 0, 0, false);
    if (want_float) {
        int x = alloc_x(j);
        sse_rr(j, 0x66, 0x6E, x, RAX, 1);                  /* movq xmm, rax */
        return x;
    }
    int r = alloc_g(j);
    op_rr(j, 0x89, r, RAX);
    return r;
}

static int32_t fp_off(Code *c) { return (int32_t)c->off; }

/* float operand forms: a local double, a constant, or a register */
typedef struct { int kind; int r; int32_t disp; int idx; } FOp;   /* kind 0 reg, 1 local, 2 const */

static FOp fop(J *j, Code *c)
{
    FOp o = { 0, 0, 0, 0 };
    if (c->ev == ev_lload_f64) { o.kind = 1; o.disp = fp_off(c); return o; }
    if (c->ev == ev_const && is_floaty(c)) { o.kind = 2; o.idx = pool_add(j, (uint64_t)c->k.u, 0); return o; }
    o.r = gen_f(j, c);
    return o;
}

/* dst (a register) op= operand */
static void fop_apply(J *j, int sseop, int dst, FOp o)
{
    if (o.kind == 1) sse_rm(j, 0xF2, sseop, dst, FP, o.disp, 0);
    else if (o.kind == 2) sse_rip(j, 0xF2, sseop, dst, o.idx);
    else { sse_rr(j, 0xF2, sseop, dst, o.r, 0); free_x(j, o.r); }
}

static int fop_into_reg(J *j, FOp o)
{
    if (o.kind == 0) return o.r;
    int x = alloc_x(j);
    if (o.kind == 1) sse_rm(j, 0xF2, 0x10, x, FP, o.disp, 0);
    else sse_rip(j, 0xF2, 0x10, x, o.idx);
    return x;
}

static int float_binop(J *j, Code *c, int sseop)
{
    FOp a = fop(j, c->a);
    FOp b = fop(j, c->b);
    int d = fop_into_reg(j, a);
    fop_apply(j, sseop, d, b);
    return d;
}

static void fail_stub(J *j, int line, int code, int skip_label)
{
    /* jit_fail(x, line, code): never returns */
    (void)skip_label;
    op_rr(j, 0x89, RDI, CX);
    mov_ri(j, RSI, (uint64_t)line);
    mov_ri(j, RDX, (uint64_t)code);
    call_abs(j, (void *)jit_fail);
}

static int cmp_float(J *j, Code *c, int op)
{
    /* the interpreter's C comparisons: false on NaN except != */
    int a = gen_f(j, c->a);
    FOp b = fop(j, c->b);
    int r = alloc_g(j);
    int bx = fop_into_reg(j, b);
    switch (op) {
    case '<':  sse_rr(j, 0x66, 0x2E, bx, a, 0); setcc(j, CC_A, r); break;     /* b > a */
    case P_LE: sse_rr(j, 0x66, 0x2E, bx, a, 0); setcc(j, CC_AE, r); break;
    case '>':  sse_rr(j, 0x66, 0x2E, a, bx, 0); setcc(j, CC_A, r); break;
    case P_GE: sse_rr(j, 0x66, 0x2E, a, bx, 0); setcc(j, CC_AE, r); break;
    case P_EQ: case P_NE: {
        int t = alloc_g(j);
        sse_rr(j, 0x66, 0x2E, a, bx, 0);
        if (op == P_EQ) { setcc(j, CC_E, r); setcc(j, CC_NP, t); op_rr(j, 0x21, r, t); }
        else { setcc(j, CC_NE, r); setcc(j, CC_P, t); op_rr(j, 0x09, r, t); }
        free_g(j, t);
        break;
    }
    }
    free_x(j, a);
    free_x(j, bx);
    return r;
}

static int cmp_int(J *j, Code *c, int op)
{
    int a = gen_i(j, c->a);
    int b = gen_i(j, c->b);
    op_rr(j, 0x39, a, b);                                  /* cmp a, b */
    int cc = op == '<' ? CC_L : op == '>' ? CC_G : op == P_LE ? CC_LE : op == P_GE ? CC_GE : op == P_EQ ? CC_E : CC_NE;
    setcc(j, cc, a);
    free_g(j, b);
    return a;
}

static int op_of(EvalFn f, EvalFn lt, EvalFn gt, EvalFn le, EvalFn ge, EvalFn eq, EvalFn ne)
{
    return f == lt ? '<' : f == gt ? '>' : f == le ? P_LE : f == ge ? P_GE : f == eq ? P_EQ : f == ne ? P_NE : 0;
}

/* a native engine function with a float/handle shape */
static int gen_shape(J *j, Code *c, int shape_kind)
{
    /* evaluate arguments into temporaries first */
    int n = c->n;
    int regs[4];
    bool fl[4];
    for (int i = 0; i < n; i++) {
        Type *pt = type_unconst(((Func *)c->p)->sig->params[i]);
        fl[i] = type_is_float(pt);
        regs[i] = fl[i] ? gen_f(j, c->list[i]) : gen_i(j, c->list[i]);
    }
    unsigned gk = 0, xk = 0;
    for (int i = 0; i < n; i++) { if (fl[i]) xk |= 1u << (regs[i] - 8); else gk |= 1u << (regs[i] - R8); }
    spill(j, gk, xk, true);
    int fi = 0, ii = 0;
    static const int iregs[2] = { RDI, RSI };
    for (int i = 0; i < n; i++) {
        Type *pt = type_unconst(((Func *)c->p)->sig->params[i]);
        if (fl[i]) {
            if (pt->k == T_F32) sse_rr(j, 0xF2, 0x5A, fi, regs[i], 0);   /* cvtsd2ss xmm_fi, reg */
            else sse_rr(j, 0xF2, 0x10, fi, regs[i], 0);                   /* movsd */
            fi++;
            free_x(j, regs[i]);
        } else {
            op_rr(j, 0x89, iregs[ii++], regs[i]);
            free_g(j, regs[i]);
        }
    }
    call_abs(j, ((Func *)c->p)->native->fn);
    spill(j, 0, 0, false);
    Type *rt = type_unconst(((Func *)c->p)->sig->ret);
    if (rt->k == T_F32) { int x = alloc_x(j); sse_rr(j, 0xF3, 0x5A, x, 0, 0); return x; }   /* cvtss2sd x, xmm0 */
    if (rt->k == T_FLOAT) { int x = alloc_x(j); sse_rr(j, 0xF2, 0x10, x, 0, 0); return x; }
    int r = alloc_g(j);
    if (rt->k != T_VOID) op_rr(j, 0x89, r, RAX); else mov_ri(j, r, 0);
    (void)shape_kind;
    return r;
}

/* a call to a Cm7 function that takes numbers: arguments computed here,
 * straight into the callee's frame; -1 if this call doesn't qualify */
static int gen_call(J *j, Code *c, bool want_float)
{
    Func *f = c->p;
    if (!f->simple || !f->body) return -1;
    for (int i = 0; i < c->n; i++) {
        if (f->pkind[i] == 2) return -1;
        if (f->pkind[i] == 3 && !(c->list[i]->ev == ev_lagg || c->list[i]->ev == ev_gagg)) return -1;
    }
    if (j->calldepth >= 16) return -1;
    int slot = j->callslots + 16 * j->calldepth++;
    /* reserve the frame: nf = stack + align16(sp); sp = nf_off + frame */
    load_rm(j, RAX, CX, (int32_t)offsetof(Ctx, sp));
    add_imm(j, RAX, 15);
    rex(j, 1, 0, 0, RAX, false); put(j, 0x83); modrr(j, 4, RAX); put(j, 0xF0);   /* and rax, -16 */
    load_rm(j, RDX, CX, (int32_t)offsetof(Ctx, sp));
    store_mr(j, FP, slot + 8, RDX);                       /* old sp */
    mov_ri(j, RDX, (uint64_t)(uintptr_t)&f->frame);        /* the callee's frame size, read now: */
    rex(j, 0, RDX, 0, RDX, false); put(j, 0x63 - 0x63 + 0x8B); mem(j, RDX, RDX, 0);   /* mov edx, [rdx] (an int) */
    lea(j, RCX, RAX, 64);
    op_rr(j, 0x01, RCX, RDX);                              /* rcx = nf_off + frame + 64 */
    rex(j, 1, RCX, 0, CX, false); put(j, 0x3B); mem(j, RCX, CX, (int32_t)offsetof(Ctx, size));   /* cmp rcx, [r14+size] */
    int ok = new_label(j);
    jcc(j, CC_BE, ok);
    fail_stub(j, c->line, 5, ok);
    bind(j, ok);
    lea(j, RCX, RAX, 0);
    op_rr(j, 0x01, RCX, RDX);
    store_mr(j, CX, (int32_t)offsetof(Ctx, sp), RCX);     /* sp = nf_off + frame: arguments may call too */
    rex(j, 1, RAX, 0, CX, false); put(j, 0x03); mem(j, RAX, CX, (int32_t)offsetof(Ctx, stack));   /* add rax, [r14+stack] */
    store_mr(j, FP, slot, RAX);                            /* nf */
    for (int i = 0; i < c->n; i++) {
        Code *a = c->list[i];
        if (f->pkind[i] == 3) {
            /* a plain struct from a variable: copy its bytes, 8 at a time */
            int size = f->sig->params[i]->size;
            if (a->ev == ev_lagg) lea(j, RSI, FP, (int32_t)a->off);
            else mov_ri(j, RSI, (uint64_t)(uintptr_t)a->p);
            load_rm(j, RDI, FP, slot);
            for (int b = 0; b + 8 <= size; b += 8) { load_rm(j, RAX, RSI, b); store_mr(j, RDI, f->poff[i] + b, RAX); }
            for (int b = size & ~7; b < size; b++) {
                rex(j, 0, RAX, 0, RSI, false); put(j, 0x0F); put(j, 0xB6); mem(j, RAX, RSI, b);   /* movzx eax, byte */
                rex(j, 0, RAX, 0, RDI, true); put(j, 0x88); mem(j, RAX, RDI, f->poff[i] + b);
            }
            continue;
        }
        if (f->pkind[i] == 1) {
            int x = gen_f(j, a);
            load_rm(j, RAX, FP, slot);
            sse_rm(j, 0xF2, 0x11, x, RAX, f->poff[i], 0);
            free_x(j, x);
        } else {
            int r = gen_i(j, a);
            load_rm(j, RAX, FP, slot);
            store_mr(j, RAX, f->poff[i], r);
            free_g(j, r);
        }
    }
    spill(j, 0, 0, true);
    op_rr(j, 0x89, RDI, CX);
    mov_ri(j, RSI, (uint64_t)(uintptr_t)f);
    load_rm(j, RDX, FP, slot);
    call_abs(j, (void *)jit_enter);
    spill(j, 0, 0, false);
    load_rm(j, RAX, FP, slot + 8);
    store_mr(j, CX, (int32_t)offsetof(Ctx, sp), RAX);     /* sp back */
    j->calldepth--;
    if (want_float) {
        int x = alloc_x(j);
        sse_rm(j, 0xF2, 0x10, x, CX, (int32_t)offsetof(Ctx, ret), 0);
        return x;
    }
    int r = alloc_g(j);
    load_rm(j, r, CX, (int32_t)offsetof(Ctx, ret));
    return r;
}

static bool is_shape_ev(EvalFn f)
{
    return f == ev_sh_f0 || f == ev_sh_f1 || f == ev_sh_f2 || f == ev_sh_f3 || f == ev_sh_f4 || f == ev_sh_fffi
        || f == ev_sh_d1 || f == ev_sh_d2 || f == ev_sh_f_pf || f == ev_sh_v_pf || f == ev_sh_p_f;
}

static int gen_f(J *j, Code *c)
{
    EvalFn e = c->ev;
    if (!e) { j->ok = false; return alloc_x(j); }
    if (e == ev_const) { int x = alloc_x(j); sse_rip(j, 0xF2, 0x10, x, pool_add(j, (uint64_t)c->k.u, 0)); return x; }
    if (e == ev_lload_f64) { int x = alloc_x(j); sse_rm(j, 0xF2, 0x10, x, FP, fp_off(c), 0); return x; }
    if (e == ev_lload_f32) { int x = alloc_x(j); sse_rm(j, 0xF3, 0x5A, x, FP, fp_off(c), 0); return x; }   /* cvtss2sd x, [m] */
    if (e == ev_gload_f64 || e == ev_gload_f32) {
        int x = alloc_x(j);
        mov_ri(j, RAX, (uint64_t)(uintptr_t)c->p);
        sse_rm(j, e == ev_gload_f64 ? 0xF2 : 0xF3, e == ev_gload_f64 ? 0x10 : 0x5A, x, RAX, 0, 0);
        return x;
    }
    if (e == ev_vf32_l) {
        int x = alloc_x(j);
        int skip = new_label(j);
        load_rm(j, RAX, FP, fp_off(c->a));
        rex(j, 1, RAX, 0, RAX, false); put(j, 0x85); modrr(j, RAX, RAX);   /* test rax, rax */
        jcc(j, CC_NE, skip);
        fail_stub(j, c->line, 2, skip);
        bind(j, skip);
        sse_rm(j, 0xF3, 0x5A, x, RAX, (int32_t)c->off, 0);
        return x;
    }
    /* fused and plain float maths */
    struct { EvalFn f[8]; int op; } ar[4] = {
        { { ev_add_f, ev_addf_lk, ev_addf_kl, ev_addf_ll, ev_addf_xk, ev_addf_kx, ev_addf_lx, ev_addf_xl }, 0x58 },
        { { ev_sub_f, ev_subf_lk, ev_subf_kl, ev_subf_ll, ev_subf_xk, ev_subf_kx, ev_subf_lx, ev_subf_xl }, 0x5C },
        { { ev_mul_f, ev_mulf_lk, ev_mulf_kl, ev_mulf_ll, ev_mulf_xk, ev_mulf_kx, ev_mulf_lx, ev_mulf_xl }, 0x59 },
        { { ev_div_f, ev_divf_lk, ev_divf_kl, ev_divf_ll, ev_divf_xk, ev_divf_kx, ev_divf_lx, ev_divf_xl }, 0x5E },
    };
    for (int k = 0; k < 4; k++)
        for (int m = 0; m < 8; m++)
            if (e == ar[k].f[m]) return float_binop(j, c, ar[k].op);
    if (e == ev_neg_f) {
        int x = gen_f(j, c->a);
        sse_rip(j, 0x66, 0x57, x, pool_add(j, 0x8000000000000000ull, 0x8000000000000000ull));   /* xorpd */
        return x;
    }
    if (e == ev_i2f) {
        int r = gen_i(j, c->a);
        int x = alloc_x(j);
        sse_rr(j, 0x66, 0x57, x, x, 0);                     /* xorpd x, x: no false dependency */
        sse_rr(j, 0xF2, 0x2A, x, r, 1);                     /* cvtsi2sd x, r64 */
        free_g(j, r);
        return x;
    }
    if (e == ev_pass && c->a && is_floaty(c->a)) return gen_f(j, c->a);
    if (e == ev_cond) {
        int r = gen_i(j, c->a);
        int lelse = new_label(j), lend = new_label(j);
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
        free_g(j, r);
        jcc(j, CC_E, lelse);
        int x = gen_f(j, c->b);
        jmp(j, lend);
        bind(j, lelse);
        free_x(j, x);
        int y = gen_f(j, c->c);
        if (y != x) { sse_rr(j, 0xF2, 0x10, x, y, 0); free_x(j, y); j->xmm_used |= 1u << (x - 8); }
        bind(j, lend);
        return x;
    }
    if (e == ev_assign_lf) {
        int x = gen_f(j, c->b);
        sse_rm(j, 0xF2, 0x11, x, FP, fp_off(c->a), 0);
        return x;
    }
    if (e == ev_addassign_lf) {
        int x = gen_f(j, c->b);
        int d = alloc_x(j);
        sse_rm(j, 0xF2, 0x10, d, FP, fp_off(c->a), 0);
        int op = c->op == '+' ? 0x58 : c->op == '-' ? 0x5C : c->op == '*' ? 0x59 : 0x5E;
        sse_rr(j, 0xF2, op, d, x, 0);
        sse_rm(j, 0xF2, 0x11, d, FP, fp_off(c->a), 0);
        free_x(j, x);
        return d;
    }
    if ((e == ev_load_f32_self || e == ev_load_self) && c->ad && addr_ok(c)) {
        int r = gen_addr(j, c);
        int x = alloc_x(j);
        if (e == ev_load_f32_self || type_unconst(c->t)->k == T_F32) sse_rm(j, 0xF3, 0x5A, x, r, 0, 0);
        else sse_rm(j, 0xF2, 0x10, x, r, 0, 0);
        free_g(j, r);
        return x;
    }
    if (e == ev_assign && c->a && c->a->ad && addr_ok(c->a) && is_floaty(c)) {
        int x = gen_f(j, c->b);
        int r = gen_addr(j, c->a);
        if (type_unconst(c->a->t)->k == T_F32) {
            sse_rr(j, 0xF2, 0x5A, 0, x, 0); sse_rm(j, 0xF3, 0x11, 0, r, 0, 0);
            sse_rr(j, 0xF3, 0x5A, x, 0, 0);               /* the stored (rounded) value is the result */
        } else sse_rm(j, 0xF2, 0x11, x, r, 0, 0);
        free_g(j, r);
        return x;
    }
    if (e == ev_call_simple) { int r = gen_call(j, c, true); if (r >= 0) return r; }
    if (is_shape_ev(e)) return gen_shape(j, c, 0);
    return gen_fallback(j, c, true);
}

static int gen_i(J *j, Code *c)
{
    EvalFn e = c->ev;
    if (!e) { j->ok = false; return alloc_g(j); }
    if (e == ev_const) { int r = alloc_g(j); mov_ri(j, r, (uint64_t)c->k.u); return r; }
    if (e == ev_lload_i64 || e == ev_lload_ptr || e == ev_lload_u8 || e == ev_lload_i8 || e == ev_lload_i16
        || e == ev_lload_u16 || e == ev_lload_i32 || e == ev_lload_u32) {
        int r = alloc_g(j);
        if (e == ev_lload_ptr) load_rm(j, r, FP, fp_off(c));
        else load_int(j, r, c->t, FP, fp_off(c));
        return r;
    }
    if (e == ev_gload_i64 || e == ev_gload_u8 || e == ev_gload_i8 || e == ev_gload_i16 || e == ev_gload_u16
        || e == ev_gload_i32 || e == ev_gload_u32) {
        int r = alloc_g(j);
        mov_ri(j, RAX, (uint64_t)(uintptr_t)c->p);
        load_int(j, r, c->t, RAX, 0);
        return r;
    }
    if (e == ev_add_i || e == ev_sub_i || e == ev_mul_i) {
        int a = gen_i(j, c->a), b = gen_i(j, c->b);
        if (e == ev_mul_i) { rex(j, 1, a, 0, b, false); put(j, 0x0F); put(j, 0xAF); modrr(j, a, b); }
        else op_rr(j, e == ev_add_i ? 0x01 : 0x29, a, b);
        free_g(j, b);
        return a;
    }
    if (e == ev_div_i || e == ev_mod_i) {
        int a = gen_i(j, c->a), b = gen_i(j, c->b);
        int ok = new_label(j), neg1 = new_label(j), done = new_label(j);
        rex(j, 1, b, 0, b, false); put(j, 0x85); modrr(j, b, b);     /* test b, b */
        jcc(j, CC_NE, ok);
        fail_stub(j, c->line, 1, ok);
        bind(j, ok);
        rex(j, 1, 0, 0, b, false); put(j, 0x83); modrr(j, 7, b); put(j, 0xFF);   /* cmp b, -1 */
        jcc(j, CC_E, neg1);
        op_rr(j, 0x89, RAX, a);
        rex(j, 1, 0, 0, 0, false); put(j, 0x99);                       /* cqo */
        rex(j, 1, 0, 0, b, false); put(j, 0xF7); modrr(j, 7, b);      /* idiv b */
        op_rr(j, 0x89, a, e == ev_div_i ? RAX : RDX);
        jmp(j, done);
        bind(j, neg1);
        if (e == ev_div_i) { rex(j, 1, 0, 0, a, false); put(j, 0xF7); modrr(j, 3, a); }   /* neg a */
        else mov_ri(j, a, 0);
        bind(j, done);
        free_g(j, b);
        return a;
    }
    struct { EvalFn f; int op; } u32ops[] = {
        { ev_u32_add, 0x01 }, { ev_u32_sub, 0x29 }, { ev_u32_xor, 0x31 }, { ev_u32_and, 0x21 }, { ev_u32_or, 0x09 },
    };
    for (size_t k = 0; k < sizeof u32ops / sizeof u32ops[0]; k++)
        if (e == u32ops[k].f) {
            int a = gen_i(j, c->a), b = gen_i(j, c->b);
            op_rr(j, u32ops[k].op, a, b);
            wrap(j, a, T_U32);
            free_g(j, b);
            return a;
        }
    if (e == ev_u32_mul) {
        int a = gen_i(j, c->a), b = gen_i(j, c->b);
        rex(j, 1, a, 0, b, false); put(j, 0x0F); put(j, 0xAF); modrr(j, a, b);
        wrap(j, a, T_U32);
        free_g(j, b);
        return a;
    }
    if (e == ev_u32_shr || e == ev_u32_shl) {
        /* counts 0..31 here are exact; others go to the interpreter's rules */
        if (!(c->b->is_const && c->b->k.i >= 0 && c->b->k.i < 32)) return gen_fallback(j, c, false);
        int a = gen_i(j, c->a);
        rex(j, 1, 0, 0, a, false); put(j, 0xC1); modrr(j, e == ev_u32_shr ? 5 : 4, a); put(j, (int)c->b->k.i);
        wrap(j, a, T_U32);
        return a;
    }
    int cop = op_of(e, ev_lt_f, ev_gt_f, ev_le_f, ev_ge_f, ev_eq_f, ev_ne_f);
    if (!cop) cop = op_of(e, ev_lt_fk, ev_gt_fk, ev_le_fk, ev_ge_fk, ev_eq_fk, ev_ne_fk);
    if (cop) return cmp_float(j, c, cop);
    cop = op_of(e, ev_lt_i, ev_gt_i, ev_le_i, ev_ge_i, ev_eq_i, ev_ne_i);
    if (!cop) cop = op_of(e, ev_lt_ik, ev_gt_ik, ev_le_ik, ev_ge_ik, ev_eq_ik, ev_ne_ik);
    if (cop) return cmp_int(j, c, cop);
    if (e == ev_and || e == ev_or) {
        int r = gen_i(j, c->a);
        int done = new_label(j);
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
        setcc(j, CC_NE, r);
        jcc(j, e == ev_and ? CC_E : CC_NE, done);          /* short circuit: r is the answer */
        free_g(j, r);
        int s = gen_i(j, c->b);
        rex(j, 1, s, 0, s, false); put(j, 0x85); modrr(j, s, s);
        setcc(j, CC_NE, s);
        if (s != r) { op_rr(j, 0x89, r, s); free_g(j, s); j->gp_used |= 1u << (r - R8); }
        bind(j, done);
        return r;
    }
    if (e == ev_not || e == ev_i2b) {
        int r = gen_i(j, c->a);
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
        setcc(j, e == ev_not ? CC_E : CC_NE, r);
        return r;
    }
    if (e == ev_f2b) {
        int x = gen_f(j, c->a);
        int z = alloc_x(j);
        int r = alloc_g(j), t = alloc_g(j);
        sse_rr(j, 0x66, 0x57, z, z, 0);
        sse_rr(j, 0x66, 0x2E, x, z, 0);
        setcc(j, CC_NE, r); setcc(j, CC_P, t); op_rr(j, 0x09, r, t);
        free_g(j, t); free_x(j, z); free_x(j, x);
        return r;
    }
    if (e == ev_neg_i) {
        int r = gen_i(j, c->a);
        rex(j, 1, 0, 0, r, false); put(j, 0xF7); modrr(j, 3, r);
        wrap(j, r, (TypeKind)c->off2);
        return r;
    }
    if (e == ev_i2i) { int r = gen_i(j, c->a); wrap(j, r, (TypeKind)c->off2); return r; }
    if (e == ev_pass && c->a && !is_floaty(c->a)) return gen_i(j, c->a);
    if (e == ev_f2i) {
        /* exact for everything but NaN and out-of-range, which go to the interpreter's rules */
        int x = gen_f(j, c->a);
        int r = alloc_g(j);
        int ok = new_label(j);
        sse_rr(j, 0xF2, 0x2C, r, x, 1);                      /* cvttsd2si r64, x */
        mov_ri(j, RAX, 0x8000000000000000ull);
        op_rr(j, 0x39, r, RAX);
        jcc(j, CC_NE, ok);
        spill(j, 1u << (r - R8), 0, true);
        sse_rr(j, 0xF2, 0x10, 0, x, 0);                      /* movsd xmm0, x */
        call_abs(j, (void *)jit_f2i);
        op_rr(j, 0x89, r, RAX);
        spill(j, 1u << (r - R8), 0, false);
        bind(j, ok);
        free_x(j, x);
        wrap(j, r, (TypeKind)c->off2);
        return r;
    }
    if (e == ev_cond) {
        int r = gen_i(j, c->a);
        int lelse = new_label(j), lend = new_label(j);
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
        free_g(j, r);
        jcc(j, CC_E, lelse);
        int a = gen_i(j, c->b);
        jmp(j, lend);
        bind(j, lelse);
        free_g(j, a);
        int b = gen_i(j, c->c);
        if (b != a) { op_rr(j, 0x89, a, b); free_g(j, b); j->gp_used |= 1u << (a - R8); }
        bind(j, lend);
        return a;
    }
    if (e == ev_assign_li) {
        int r = gen_i(j, c->b);
        store_mr(j, FP, fp_off(c->a), r);
        return r;
    }
    if (e == ev_inc_li) {
        int r = alloc_g(j);
        load_rm(j, r, FP, fp_off(c->a));
        if (c->op) {                                        /* postfix: old value */
            int t = alloc_g(j);
            op_rr(j, 0x89, t, r);
            mov_ri(j, RAX, (uint64_t)c->k.i);
            op_rr(j, 0x01, t, RAX);
            store_mr(j, FP, fp_off(c->a), t);
            free_g(j, t);
        } else {
            mov_ri(j, RAX, (uint64_t)c->k.i);
            op_rr(j, 0x01, r, RAX);
            store_mr(j, FP, fp_off(c->a), r);
        }
        return r;
    }
    if (e == ev_addassign_li) {
        int b = gen_i(j, c->b);
        int r = alloc_g(j);
        load_rm(j, r, FP, fp_off(c->a));
        op_rr(j, c->op == '+' ? 0x01 : 0x29, r, b);
        store_mr(j, FP, fp_off(c->a), r);
        free_g(j, b);
        return r;
    }
    if (e == ev_assign && c->a && (c->a->ad == ad_local) && type_is_int(c->t)) {
        int r = gen_i(j, c->b);
        store_int(j, c->t, FP, fp_off(c->a), r);
        load_int(j, r, c->t, FP, fp_off(c->a));
        return r;
    }
    if (e == ev_load_self && c->ad && addr_ok(c) && type_is_scalar(c->t) && !c->t->has_refs && !type_is_float(c->t)) {
        int r = gen_addr(j, c);
        if (type_is_int(c->t)) load_int(j, r, c->t, r, 0); else load_rm(j, r, r, 0);
        return r;
    }
    if (e == ev_assign && c->a && c->a->ad && addr_ok(c->a) && type_is_int(c->t)) {
        int v = gen_i(j, c->b);
        int r = gen_addr(j, c->a);
        store_int(j, c->t, r, 0, v);
        load_int(j, v, c->t, r, 0);
        free_g(j, r);
        return v;
    }
    if (e == ev_opassign_lu32 && c->a->ad == ad_local) {
        int op = c->op;
        bool sh = op == P_SHL || op == P_SHR;
        if (!sh || (c->b->is_const && c->b->k.i >= 0 && c->b->k.i < 32)) {
            int b = sh ? -1 : gen_i(j, c->b);
            int r = alloc_g(j);
            load_int(j, r, &ty_u32, FP, fp_off(c->a));
            switch (op) {
            case '+': op_rr(j, 0x01, r, b); break;
            case '-': op_rr(j, 0x29, r, b); break;
            case '^': op_rr(j, 0x31, r, b); break;
            case '&': op_rr(j, 0x21, r, b); break;
            case '|': op_rr(j, 0x09, r, b); break;
            case '*': rex(j, 1, r, 0, b, false); put(j, 0x0F); put(j, 0xAF); modrr(j, r, b); break;
            case P_SHL: case P_SHR:
                rex(j, 1, 0, 0, r, false); put(j, 0xC1); modrr(j, op == P_SHR ? 5 : 4, r); put(j, (int)c->b->k.i); break;
            default: j->ok = false; break;
            }
            wrap(j, r, T_U32);
            store_int(j, &ty_u32, FP, fp_off(c->a), r);
            if (b >= 0) free_g(j, b);
            return r;
        }
    }
    if (e == ev_call_simple) { int r = gen_call(j, c, false); if (r >= 0) return r; }
    if (is_shape_ev(e)) return gen_shape(j, c, 0);
    return gen_fallback(j, c, false);
}

/* evaluate for effect */
static void gen_discard(J *j, Code *c)
{
    if (is_shape_ev(c->ev)) {
        Type *rt = type_unconst(((Func *)c->p)->sig->ret);
        if (type_is_float(rt)) free_x(j, gen_shape(j, c, 0)); else free_g(j, gen_shape(j, c, 0));
        return;
    }
    if (!c->t || c->t->has_refs || c->t->k == T_PTR || !type_is_scalar(c->t)) {
        /* let the interpreter's discard handle ownership */
        mov_ri(j, RDI, (uint64_t)(uintptr_t)c);
        op_rr(j, 0x89, RSI, CX);
        call_abs(j, (void *)jit_discard);
        return;
    }
    if (is_floaty(c)) free_x(j, gen_f(j, c));
    else free_g(j, gen_i(j, c));
}

/* ---- statements ------------------------------------------------------ */

static void gen_stmt(J *j, Code *c);

static void set_line(J *j, int line)
{
    rex(j, 0, 0, 0, CX, false); put(j, 0xC7); mem(j, 0, CX, (int32_t)offsetof(Ctx, line)); put32(j, (uint32_t)line);
}

/* a statement the JIT doesn't know: run it with the interpreter, then
 * act on what it says (break, continue, return) */
static void stmt_fallback(J *j, Code *c)
{
    note_fallback(j->f, (void *)c->ex, "stmt");
    mov_ri(j, RDI, (uint64_t)(uintptr_t)c);
    op_rr(j, 0x89, RSI, CX);
    call_abs(j, (void *)c->ex);
    int next = new_label(j);
    put(j, 0x85); put(j, 0xC0);                              /* test eax, eax (EX_NEXT = 0) */
    jcc(j, CC_E, next);
    if (j->nloop) {
        int notbrk = new_label(j), notcont = new_label(j);
        put(j, 0x83); put(j, 0xF8); put(j, EX_BREAK); jcc(j, CC_NE, notbrk); jmp(j, j->brk[j->nloop - 1]); bind(j, notbrk);
        put(j, 0x83); put(j, 0xF8); put(j, EX_CONTINUE); jcc(j, CC_NE, notcont); jmp(j, j->cont[j->nloop - 1]); bind(j, notcont);
    }
    jmp(j, j->epilogue);                                     /* return / break out of the function: pass it on */
    bind(j, next);
}

static void loop_push(J *j, int brk, int cont)
{
    if (j->nloop == 64) { j->ok = false; return; }
    j->brk[j->nloop] = brk;
    j->cont[j->nloop++] = cont;
}

static int test_cond(J *j, Code *cond, int false_label)
{
    int r = gen_i(j, cond);
    rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
    free_g(j, r);
    jcc(j, CC_E, false_label);
    return 0;
}

static void gen_stmt(J *j, Code *c)
{
    ExecFn e = c->ex;
    if (!j->ok) return;
    if (e == ex_block) {
        for (int i = 0; i < c->n; i++) gen_stmt(j, c->list[i]);
        return;
    }
    if (e == ex_nop) return;
    if (e == ex_expr_plain) {
        set_line(j, c->line);
        gen_discard(j, c->a);
        return;
    }
    if (e == ex_decl_f || e == ex_decl_i || e == ex_decl_scalar) {
        set_line(j, c->line);
        Type *t = c->t;
        if (type_is_float(t)) {
            int x;
            if (c->a) x = gen_f(j, c->a);
            else { x = alloc_x(j); sse_rr(j, 0x66, 0x57, x, x, 0); }
            if (t->k == T_F32) { sse_rr(j, 0xF2, 0x5A, 0, x, 0); sse_rm(j, 0xF3, 0x11, 0, FP, (int32_t)c->off, 0); }
            else sse_rm(j, 0xF2, 0x11, x, FP, (int32_t)c->off, 0);
            free_x(j, x);
        } else {
            int r;
            if (c->a) r = gen_i(j, c->a);
            else { r = alloc_g(j); mov_ri(j, r, 0); }
            store_int(j, t, FP, (int32_t)c->off, r);
            free_g(j, r);
        }
        return;
    }
    if (e == ex_decl && c->op == 0 && !c->p2 && c->a && c->a->ev == ev_build && c->a->off == c->off
        && c->t->k == T_STRUCT && !c->t->has_refs && !c->t->has_fns) {
        /* struct s = { a, b, ... }: zero it, then store each value */
        bool all_scalar = true;
        for (int i = 0; i < c->a->n; i++) if (!type_is_num(c->a->list[i]->t)) all_scalar = false;
        if (all_scalar) {
            set_line(j, c->line);
            int z = alloc_g(j);
            mov_ri(j, z, 0);
            int size = c->t->size;
            for (int b = 0; b + 8 <= size; b += 8) store_mr(j, FP, (int32_t)c->off + b, z);
            for (int b = size & ~7; b < size; b++) { rex(j, 0, z, 0, FP, true); put(j, 0x88); mem(j, z, FP, (int32_t)c->off + b); }
            free_g(j, z);
            for (int i = 0; i < c->a->n; i++) {
                Code *it = c->a->list[i];
                int32_t at = (int32_t)(c->off + it->off2);
                if (type_is_float(it->t)) {
                    int x = gen_f(j, it);
                    if (it->t->k == T_F32) { sse_rr(j, 0xF2, 0x5A, 0, x, 0); sse_rm(j, 0xF3, 0x11, 0, FP, at, 0); }
                    else sse_rm(j, 0xF2, 0x11, x, FP, at, 0);
                    free_x(j, x);
                } else {
                    int r = gen_i(j, it);
                    store_int(j, it->t, FP, at, r);
                    free_g(j, r);
                }
            }
            return;
        }
    }
    if (e == ex_decl && c->op == 0 && !c->p2 && c->a && type_is_scalar(c->t) && !c->t->has_refs && !type_is_float(c->t)) {
        set_line(j, c->line);
        int r = gen_i(j, c->a);
        if (type_is_int(c->t)) store_int(j, c->t, FP, (int32_t)c->off, r);
        else store_mr(j, FP, (int32_t)c->off, r);
        free_g(j, r);
        return;
    }
    if (e == ex_if) {
        set_line(j, c->line);
        int lelse = new_label(j), lend = new_label(j);
        test_cond(j, c->a, lelse);
        gen_stmt(j, c->b);
        if (c->c) jmp(j, lend);
        bind(j, lelse);
        if (c->c) gen_stmt(j, c->c);
        bind(j, lend);
        return;
    }
    if (e == ex_while) {
        int top = new_label(j), brk = new_label(j);
        bind(j, top);
        set_line(j, c->line);
        test_cond(j, c->a, brk);
        loop_push(j, brk, top);
        gen_stmt(j, c->b);
        j->nloop--;
        jmp(j, top);
        bind(j, brk);
        return;
    }
    if (e == ex_do) {
        int top = new_label(j), cont = new_label(j), brk = new_label(j);
        bind(j, top);
        loop_push(j, brk, cont);
        gen_stmt(j, c->b);
        j->nloop--;
        bind(j, cont);
        set_line(j, c->line);
        int r = gen_i(j, c->a);
        rex(j, 1, r, 0, r, false); put(j, 0x85); modrr(j, r, r);
        free_g(j, r);
        jcc(j, CC_NE, top);
        bind(j, brk);
        return;
    }
    if (e == ex_for) {
        int top = new_label(j), cont = new_label(j), brk = new_label(j);
        if (c->a) gen_stmt(j, c->a);
        bind(j, top);
        set_line(j, c->line);
        if (c->b) test_cond(j, c->b, brk);
        loop_push(j, brk, cont);
        gen_stmt(j, c->d);
        j->nloop--;
        bind(j, cont);
        if (c->c) gen_discard(j, c->c);
        jmp(j, top);
        bind(j, brk);
        return;
    }
    if (e == ex_break && j->nloop) { jmp(j, j->brk[j->nloop - 1]); return; }
    if (e == ex_continue && j->nloop) { jmp(j, j->cont[j->nloop - 1]); return; }
    if (e == ex_return_scalar) {
        set_line(j, c->line);
        if (is_floaty(c->a)) {
            int x = gen_f(j, c->a);
            sse_rm(j, 0xF2, 0x11, x, CX, (int32_t)offsetof(Ctx, ret), 0);
            free_x(j, x);
        } else {
            int r = gen_i(j, c->a);
            store_mr(j, CX, (int32_t)offsetof(Ctx, ret), r);
            free_g(j, r);
        }
        mov_ri(j, RAX, EX_RETURN);
        jmp(j, j->epilogue);
        return;
    }
    stmt_fallback(j, c);
}

/* ---- the function ---------------------------------------------------- */

static bool jit_enabled(void)
{
    static int on = -1;
    if (on < 0) { const char *s = getenv("CM7_JIT"); on = !(s && s[0] == '0'); }
    return on;
}

bool jit_func(Program *p, Func *f)
{
    if (!jit_enabled() || !f->body || f->native || f->jit_code) return false;
    J j = { .ok = true, .f = f };
    j.scratch = (f->frame + 15) & ~15;
    j.callslots = j.scratch + 8 * 32;
    j.epilogue = new_label(&j);

    /* prologue: keep rbx/r14/r15 (r15 keeps the stack aligned), rbx = x->fp */
    put(&j, 0x53);                                    /* push rbx */
    put(&j, 0x41); put(&j, 0x56);                     /* push r14 */
    put(&j, 0x41); put(&j, 0x57);                     /* push r15 */
    op_rr(&j, 0x89, CX, RSI);                         /* mov r14, rsi (x) */
    load_rm(&j, FP, CX, (int32_t)offsetof(Ctx, fp));  /* mov rbx, [r14 + fp] */

    gen_stmt(&j, f->body);
    mov_ri(&j, RAX, EX_NEXT);
    bind(&j, j.epilogue);
    put(&j, 0x41); put(&j, 0x5F);                     /* pop r15 */
    put(&j, 0x41); put(&j, 0x5E);                     /* pop r14 */
    put(&j, 0x5B);                                    /* pop rbx */
    put(&j, 0xC3);                                    /* ret */

    bool ok = j.ok && j.gp_used == 0 && j.xmm_used == 0;
    if (ok) {
        /* constants after the code, 16-aligned */
        while (j.n % 16) put(&j, 0xCC);
        int pool_at = j.n;
        for (int i = 0; i < j.npool; i++) { put64(&j, j.pool[i][0]); put64(&j, j.pool[i][1]); }
        for (int i = 0; i < j.nfix; i++) {
            int target = j.labels[j.fix[i].target];
            int32_t rel = target - (j.fix[i].at + 4);
            memcpy(j.b + j.fix[i].at, &rel, 4);
        }
        for (int i = 0; i < j.npfix; i++) {
            int32_t rel = (pool_at + 16 * j.pfix[i].idx) - (j.pfix[i].at + 4);
            memcpy(j.b + j.pfix[i].at, &rel, 4);
        }
        size_t size = (size_t)j.n;
        void *mem_ = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mem_ == MAP_FAILED) ok = false;
        else {
            memcpy(mem_, j.b, size);
            if (mprotect(mem_, size, PROT_READ | PROT_EXEC) != 0) { munmap(mem_, size); ok = false; }
            else {
                f->jit_code = mem_;
                f->jit_size = size;
                f->frame = j.callslots + 16 * 16;             /* spill area + call slots */
                f->body_interp = f->body->ex;
                f->body->ex = (ExecFn)mem_;
            }
        }
    }
    free(j.b); free(j.labels); free(j.fix); free(j.pool); free(j.pfix);
    (void)p;
    return ok;
}

void jit_free(Func *f)
{
    if (f->jit_code) munmap(f->jit_code, f->jit_size);
    f->jit_code = NULL;
}

#else   /* not x86-64: the interpreter does everything */

bool jit_func(Program *p, Func *f) { (void)p; (void)f; return false; }
void jit_free(Func *f) { (void)f; }

#endif

/* ---- helpers the generated code calls -------------------------------- */

void jit_fail(Ctx *x, int64_t line, int64_t code, int64_t a, int64_t b)
{
    x->line = (int)line;
    if (code == 1) rt_error(x, "division by zero");
    if (code == 3) rt_error(x, "'keep' variables only keep their value inside a voice");
    if (code == 4) rt_error(x, "index %lld is outside the array (0 .. %lld)", (long long)a, (long long)b - 1);
    if (code == 5) rt_error(x, "too many calls inside each other (endless recursion?)");
    rt_error(x, "this voice isn't playing (voice used outside a voice function?)");
}

int64_t jit_f2i(double f)
{
    if (f != f) return 0;
    if (f >= 9.2233720368547758e18) return INT64_MAX;
    if (f <= -9.2233720368547758e18) return INT64_MIN;
    return (int64_t)f;
}

Val jit_discard(Code *c, Ctx *x) { discard(x, c); Val v; v.i = 0; return v; }

/* enter a Cm7 function whose frame (arguments filled in) is nf */
void jit_enter(Ctx *x, Func *f, unsigned char *nf)
{
    unsigned char *saved_fp = x->fp;
    int saved_line = x->line;
    if (++x->depth > 20000) { x->depth = 0; rt_error(x, "too many calls inside each other (endless recursion?)"); }
    x->fp = nf;
    f->body->ex(f->body, x);
    x->depth--;
    x->fp = saved_fp;
    x->line = saved_line;
}
