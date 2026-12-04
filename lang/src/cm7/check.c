/*
 * check.c — the syntax tree becomes typed, runnable Code.
 *
 * Three passes over the top level (prelude first, then the program):
 *   1. types: struct, enum, typedef, #define
 *   2. names: function signatures (overloads), global variables
 *   3. code: global initialisers, function bodies
 * so functions may be used before they're written, unlike C.
 *
 * Every expression gets a type; conversions are made explicit; every
 * value that holds references (part, sound, string, pointers, structs with
 * those inside) is tracked as "owned" (the consumer must let go of it) or
 * "borrowed" (the consumer retains it if it keeps it).
 */
#include "run.h"

#include <math.h>
/* the start of libffi's ffi_type, to free what native.c built */
typedef struct { size_t size; unsigned short alignment; unsigned short type; void **elements; } ffi_type_like;
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  Arena                                                              */
/* ------------------------------------------------------------------ */

typedef struct Chunk { struct Chunk *next; size_t used, size; _Alignas(16) unsigned char data[]; } Chunk;

void *arena_alloc(Program *p, size_t n)
{
    n = (n + 15) & ~(size_t)15;
    Chunk *c = p->arena;
    if (!c || c->used + n > c->size) {
        size_t size = n > 65536 ? n : 65536;
        Chunk *nc = malloc(sizeof *nc + size);
        if (!nc) abort();
        nc->next = c; nc->used = 0; nc->size = size;
        p->arena = c = nc;
    }
    void *r = c->data + c->used;
    c->used += n;
    memset(r, 0, n);
    return r;
}

char *arena_strdup(Program *p, const char *s, int len)
{
    if (len < 0) len = (int)strlen(s);
    char *r = arena_alloc(p, (size_t)len + 1);
    memcpy(r, s, (size_t)len);
    r[len] = 0;
    return r;
}

static void arena_free(Program *p)
{
    Chunk *c = p->arena;
    while (c) { Chunk *n = c->next; free(c); c = n; }
    p->arena = NULL;
}

/* ------------------------------------------------------------------ */
/*  Types                                                              */
/* ------------------------------------------------------------------ */

#define PRIM(var, kind, sz, nm) Type var = { .k = kind, .size = sz, .align = sz ? sz : 1, .name = nm };
PRIM(ty_void, T_VOID, 0, "void")
PRIM(ty_bool, T_BOOL, 1, "bool")
PRIM(ty_int, T_INT, 8, "int")
PRIM(ty_float, T_FLOAT, 8, "float")
PRIM(ty_i8, T_I8, 1, "int8_t")
PRIM(ty_u8, T_U8, 1, "uint8_t")
PRIM(ty_i16, T_I16, 2, "int16_t")
PRIM(ty_u16, T_U16, 2, "uint16_t")
PRIM(ty_i32, T_I32, 4, "int32_t")
PRIM(ty_u32, T_U32, 4, "uint32_t")
PRIM(ty_u64, T_U64, 8, "uint64_t")
PRIM(ty_f32, T_F32, 4, "float32")
PRIM(ty_note, T_NOTE, 1, "note")
Type ty_duration = { .k = T_DURATION, .size = 16, .align = 8, .name = "duration" };
Type ty_string = { .k = T_STRING, .size = 8, .align = 8, .name = "string", .has_refs = true };
Type ty_part = { .k = T_PART, .size = 8, .align = 8, .name = "part", .has_refs = true };
Type ty_sound = { .k = T_SOUND, .size = 8, .align = 8, .name = "sound", .has_refs = true };
PRIM(ty_voice, T_VOICE, 8, "voice")
PRIM(ty_handle, T_HANDLE, 8, "handle")
PRIM(ty_nullt, T_NULLT, 8, "NULL")

/* types made while building a program belong to it and go with it */
static Program *building;

static Type *new_type(void)
{
    Type *t = calloc(1, sizeof *t);
    if (!t) abort();
    if (building) {
        t->owner = building;
        t->next_owned = building->types;
        building->types = t;
    }
    return t;
}

/* cache derived types only on types of the same program (never on the
 * built-in ones, which outlive every program) */
static bool can_cache(Type *base) { return base->owner && base->owner == building; }

Type *type_ptr(Type *base)
{
    if (base->ptr_to && can_cache(base)) return base->ptr_to;
    Type *t = new_type();
    t->k = T_PTR;
    t->size = sizeof(Ptr);
    t->align = 8;
    t->base = base;
    t->has_refs = true;
    if (can_cache(base)) base->ptr_to = t;
    return t;
}

Type *type_array(Type *base, int len)
{
    Type *t = new_type();
    t->k = T_ARRAY;
    t->base = base;
    t->len = len;
    t->size = len > 0 ? len * base->size : 0;
    t->align = base->align;
    t->has_refs = base->has_refs;
    t->has_fns = base->has_fns;
    return t;
}

Type *type_const(Type *t)
{
    if (t->is_const) return t;
    if (t->const_of && can_cache(t)) return t->const_of;
    Type *c = new_type();
    Program *own = c->owner;
    Type *nx = c->next_owned;
    *c = *t;
    c->owner = own;
    c->next_owned = nx;
    c->is_const = true;
    c->const_of = NULL;
    c->ptr_to = NULL;
    c->ffi = NULL;
    c->base = t;                        /* the unqualified type, for type_unconst */
    if (t->k == T_PTR || t->k == T_ARRAY) c->base = t->base;
    if (can_cache(t)) t->const_of = c;
    c->const_of = t;                    /* remember the plain one */
    c->fields_shared = true;            /* fields/sig belong to the plain one */
    return c;
}

Type *type_unconst(Type *t)
{
    if (!t->is_const) return t;
    return t->const_of ? t->const_of : t;
}

Type *type_func(Type *ret, Type **params, int n, bool variadic)
{
    Type *t = new_type();
    t->k = T_FUNC;
    t->size = t->align = 8;
    t->sig = calloc(1, sizeof *t->sig);
    t->sig->ret = ret;
    t->sig->n = n;
    t->sig->variadic = variadic;
    t->sig->params = calloc((size_t)(n ? n : 1), sizeof(Type *));
    for (int i = 0; i < n; i++) t->sig->params[i] = params[i];
    t->has_fns = true;
    t->name = "function";
    return t;
}

bool type_same(const Type *a, const Type *b)
{
    a = type_unconst((Type *)a);
    b = type_unconst((Type *)b);
    if (a == b) return true;
    if (a->k != b->k) return false;
    switch (a->k) {
    case T_PTR: return type_same(a->base, b->base);
    case T_ARRAY: return a->len == b->len && type_same(a->base, b->base);
    case T_FUNC:
        if (a->sig->n != b->sig->n || !type_same(a->sig->ret, b->sig->ret)) return false;
        for (int i = 0; i < a->sig->n; i++) if (!type_same(a->sig->params[i], b->sig->params[i])) return false;
        return true;
    case T_STRUCT: case T_ENUM: return false;     /* by identity */
    default: return true;
    }
}

bool type_is_int(const Type *t)
{
    switch (t->k) {
    case T_BOOL: case T_INT: case T_I8: case T_U8: case T_I16: case T_U16: case T_I32:
    case T_U32: case T_U64: case T_NOTE: case T_ENUM: return true;
    default: return false;
    }
}
bool type_is_float(const Type *t) { return t->k == T_FLOAT || t->k == T_F32; }
bool type_is_num(const Type *t) { return type_is_int(t) || type_is_float(t); }
bool type_is_ref(const Type *t) { return t->k == T_STRING || t->k == T_PART || t->k == T_SOUND; }
bool type_is_scalar(const Type *t)
{
    return type_is_num(t) || type_is_ref(t) || t->k == T_FUNC || t->k == T_VOICE || t->k == T_HANDLE
        || t->k == T_NULLT;
}
static bool is_agg(const Type *t) { return t->k == T_STRUCT || t->k == T_ARRAY || t->k == T_DURATION; }

const char *type_str(const Type *t, char *buf, size_t size)
{
    char inner[160];
    switch (t->k) {
    case T_PTR: snprintf(buf, size, "%s*", type_str(t->base, inner, sizeof inner)); break;
    case T_ARRAY:
        if (t->len >= 0) snprintf(buf, size, "%s[%d]", type_str(t->base, inner, sizeof inner), t->len);
        else snprintf(buf, size, "%s[]", type_str(t->base, inner, sizeof inner));
        break;
    case T_FUNC: {
        size_t n = (size_t)snprintf(buf, size, "%s(", type_str(t->sig->ret, inner, sizeof inner));
        for (int i = 0; i < t->sig->n && n < size; i++)
            n += (size_t)snprintf(buf + n, size - n, "%s%s", i ? ", " : "", type_str(t->sig->params[i], inner, sizeof inner));
        if (n < size) snprintf(buf + n, size - n, ")");
        break;
    }
    default: snprintf(buf, size, "%s%s", t->is_const ? "const " : "", t->name ? t->name : "?"); break;
    }
    return buf;
}

void type_layout_struct(Type *t)
{
    int off = 0, align = 1;
    t->has_refs = t->has_fns = false;
    for (int i = 0; i < t->nfields; i++) {
        Type *f = t->fields[i].t;
        int a = f->align ? f->align : 1;
        off = (off + a - 1) / a * a;
        t->fields[i].off = off;
        off += f->size;
        if (a > align) align = a;
        if (f->has_refs) t->has_refs = true;
        if (f->has_fns || f->k == T_FUNC) t->has_fns = true;
    }
    t->align = align;
    t->size = (off + align - 1) / align * align;
}

/* ------------------------------------------------------------------ */
/*  Symbols                                                            */
/* ------------------------------------------------------------------ */

typedef enum { SYM_TYPE, SYM_FUNC, SYM_GLOBAL, SYM_CONST, SYM_LOCAL } SymKind;

typedef struct Sym {
    SymKind k;
    const char *name;
    Type   *t;
    Func   *f;                 /* SYM_FUNC: first overload */
    void   *addr;              /* SYM_GLOBAL */
    Val     v;                 /* SYM_CONST */
    Code   *code;              /* SYM_CONST that isn't a plain number */
    int     off;               /* SYM_LOCAL */
    int     box_off;           /* boxed: slot holding the box (-1 = not boxed) */
    bool    keep;
    int     keep_slot;
    Pos     pos;
    bool    is_const;
    struct Sym *next;          /* hash chain / scope chain */
} Sym;

#define HSIZE 2048
typedef struct { Sym *b[HSIZE]; } Map;

static unsigned hash(const char *s) { unsigned h = 2166136261u; while (*s) h = (h ^ (unsigned char)*s++) * 16777619u; return h; }

static Sym *map_get(Map *m, const char *name)
{
    for (Sym *s = m->b[hash(name) % HSIZE]; s; s = s->next) if (!strcmp(s->name, name)) return s;
    return NULL;
}

static void map_put(Map *m, Sym *s)
{
    unsigned h = hash(s->name) % HSIZE;
    s->next = m->b[h];
    m->b[h] = s;
}

typedef struct Scope { struct Scope *up; Sym *syms; } Scope;

typedef struct {
    Program *p;
    Diags   *d;
    Map     *g;                /* globals */
    Func    *fn;               /* function being compiled */
    int      frame;
    Scope   *scope;
    const char **boxed;        /* names whose address is taken in fn */
    int      nboxed;
    int      loops, switches;
    Code   **keeps;            /* keep declarations of fn */
    int      nkeeps, capkeeps, keep_bytes, keep_slot;
    int      static_count;
    bool     in_prelude;
} C;

#define ERR(c, pos, ...) diag((c)->d, (pos), __VA_ARGS__)

static Code *code(C *c, Pos pos, Type *t)
{
    Code *k = arena_alloc(c->p, sizeof *k);
    k->pos = pos;
    k->line = pos.line;
    k->t = t;
    return k;
}

static Sym *sym_new(C *c, SymKind k, const char *name, Pos pos)
{
    Sym *s = arena_alloc(c->p, sizeof *s);
    s->k = k;
    s->name = name;
    s->pos = pos;
    s->box_off = -1;
    return s;
}

static Sym *lookup(C *c, const char *name)
{
    for (Scope *sc = c->scope; sc; sc = sc->up)
        for (Sym *s = sc->syms; s; s = s->next) if (!strcmp(s->name, name)) return s;
    return map_get(c->g, name);
}

static int frame_alloc(C *c, int size, int align)
{
    if (align < 1) align = 1;
    if (align > 16) align = 16;
    c->frame = (c->frame + align - 1) / align * align;
    int off = c->frame;
    c->frame += size > 0 ? size : 1;
    return off;
}

static int temp(C *c, Type *t) { return frame_alloc(c, t->size, t->align < 8 ? 8 : t->align); }

static void add_ref_local(C *c, Type *t, int off)
{
    Func *f = c->fn;
    if (!f) return;
    if (f->n_ref == f->cap_ref) {
        f->cap_ref = f->cap_ref ? f->cap_ref * 2 : 8;
        f->ref_locals = realloc(f->ref_locals, (size_t)f->cap_ref * sizeof *f->ref_locals);
        f->ref_offs = realloc(f->ref_offs, (size_t)f->cap_ref * sizeof *f->ref_offs);
    }
    f->ref_locals[f->n_ref] = t;
    f->ref_offs[f->n_ref++] = off;
}

/* ------------------------------------------------------------------ */
/*  Constant folding                                                   */
/* ------------------------------------------------------------------ */

static Ctx fold_ctx;
static bool fold_ready;

static Code *fold(C *c, Code *k)
{
    if (!k->ev || !type_is_num(k->t)) return k;
    for (Code **ch = (Code *[]){ k->a, k->b, k->c, NULL }; *ch; ch++)
        if (!(*ch)->is_const) return k;
    if (!k->a) return k;
    if (!fold_ready) { ctx_init(&fold_ctx, c->p); fold_ready = true; }
    fold_ctx.prog = c->p;
    jmp_buf trap;
    fold_ctx.trap = &trap;
    if (setjmp(trap)) { fold_ctx.trap = NULL; return k; }
    Val v = k->ev(k, &fold_ctx);
    fold_ctx.trap = NULL;
    Code *r = code(c, k->pos, k->t);
    r->ev = ev_const;
    r->k = v;
    r->is_const = true;
    return r;
}

static Code *const_int(C *c, Pos pos, Type *t, int64_t v)
{
    Code *k = code(c, pos, t);
    k->ev = ev_const;
    k->k.i = v;
    k->is_const = true;
    return k;
}

static Code *const_float(C *c, Pos pos, double v)
{
    Code *k = code(c, pos, &ty_float);
    k->ev = ev_const;
    k->k.f = v;
    k->is_const = true;
    return k;
}

/* ------------------------------------------------------------------ */
/*  Places and values                                                  */
/* ------------------------------------------------------------------ */

/* Give a place (ad set) the right readers for its type. */
static Code *place(Code *k)
{
    k->lvalue = true;
    Type *t = k->t;
    bool local = k->ad == ad_local, global = k->ad == ad_global;
    if (t->k == T_PTR) {
        k->pv = local ? pv_lload : global ? pv_gload : pv_load_self;
        return k;
    }
    if (is_agg(t)) { k->ev = local ? ev_lagg : global ? ev_gagg : ev_agg_addr; return k; }
    if (!local && !global) {
        /* ev_load needs the place in a: point a code at ourselves */
        Code *self = k;
        Code *ld = k;
        (void)self; (void)ld;
    }
    switch (t->k) {
    case T_BOOL: case T_U8: case T_NOTE: k->ev = local ? ev_lload_u8 : global ? ev_gload_u8 : NULL; break;
    case T_I8:  k->ev = local ? ev_lload_i8 : global ? ev_gload_i8 : NULL; break;
    case T_I16: k->ev = local ? ev_lload_i16 : global ? ev_gload_i16 : NULL; break;
    case T_U16: k->ev = local ? ev_lload_u16 : global ? ev_gload_u16 : NULL; break;
    case T_I32: case T_ENUM: k->ev = local ? ev_lload_i32 : global ? ev_gload_i32 : NULL; break;
    case T_U32: k->ev = local ? ev_lload_u32 : global ? ev_gload_u32 : NULL; break;
    case T_INT: case T_U64: k->ev = local ? ev_lload_i64 : global ? ev_gload_i64 : NULL; break;
    case T_FLOAT: k->ev = local ? ev_lload_f64 : global ? ev_gload_f64 : NULL; break;
    case T_F32: k->ev = local ? ev_lload_f32 : global ? ev_gload_f32 : NULL; break;
    default: k->ev = local ? ev_lload_ptr : global ? ev_gload_ptr : NULL; break;
    }
    if (!k->ev) k->ev = ev_load_self;
    return k;
}

/* the value of an expression: arrays become pointers, float32 reads as float */
static Code *rv(C *c, Code *k)
{
    if (!k) return k;
    if (k->t->k == T_ARRAY && k->lvalue) {
        Code *d = code(c, k->pos, type_ptr(k->t->base));
        d->a = k;
        d->pv = pv_decay;
        return d;
    }
    if (k->t->k == T_F32 && k->lvalue && k->ad) {
        Code *r = code(c, k->pos, &ty_float);
        *r = *k;
        r->t = &ty_float;
        r->lvalue = false;
        r->ev = (k->ad == ad_local) ? ev_lload_f32 : (k->ad == ad_global) ? ev_gload_f32 : ev_load_f32_self;
        if (k->ad == ad_vmember && k->a && k->a->ev == ev_lload_ptr) r->ev = ev_vf32_l;
        return r;
    }
    if (k->t->k == T_F32) {
        Code *r = code(c, k->pos, &ty_float);
        r->a = k;
        r->ev = ev_pass;
        r->is_const = k->is_const;
        r->k = k->k;
        return r;
    }
    return k;
}

/* make a ref/aggregate/pointer result owned */
static Code *owned(C *c, Code *k)
{
    if (k->owned || !k->t->has_refs) return k;
    if (k->t->k == T_NULLT) return k;
    Code *r = code(c, k->pos, k->t);
    r->a = k;
    r->owned = true;
    if (k->t->k == T_PTR) r->pv = pv_retain;
    else { r->ev = ev_retain; if (!type_is_ref(k->t)) r->off = temp(c, k->t); }
    return r;
}

/* ------------------------------------------------------------------ */
/*  Conversions                                                        */
/* ------------------------------------------------------------------ */

static bool sig_compatible(FuncSig *from, FuncSig *to);

/* how good a conversion is: 0 exact .. 4 lossy, -1 impossible */
static int conv_cost(Type *from, Type *to, Code *e)
{
    from = type_unconst(from);
    to = type_unconst(to);
    if (type_same(from, to)) return 0;
    if (from->k == T_F32 && to->k == T_FLOAT) return 0;
    if (from->k == T_NULLT) return (to->k == T_PTR || type_is_ref(to) || to->k == T_FUNC || to->k == T_HANDLE) ? 1 : -1;
    if (to->k == T_BOOL) return (type_is_num(from) || type_is_ref(from) || from->k == T_PTR) ? 2 : -1;
    if (type_is_int(from) && type_is_int(to)) {
        if (e && e->is_const) return 1;
        if (from->k == T_ENUM || to->k == T_ENUM) return 2;
        if (from->k == T_NOTE || to->k == T_NOTE) return 1;
        return to->k == T_INT ? 1 : 2;
    }
    if (type_is_int(from) && type_is_float(to)) return 2;
    if (type_is_float(from) && type_is_float(to)) return 1;
    if (type_is_float(from) && type_is_int(to)) return e && e->is_const && e->k.f == floor(e->k.f) ? 3 : 4;
    if (from->k == T_DURATION && (type_is_int(to) || type_is_float(to))) return 2;
    if (to->k == T_DURATION && type_is_num(from)) return e && e->is_const && e->k.i == 0 ? 1 : 3;
    if (from->k == T_PTR && to->k == T_PTR) {
        if (type_same(from->base, to->base)) return 0;
        if (type_same(type_unconst(from->base), type_unconst(to->base)) && (to->base->is_const || !from->base->is_const)) return 1;
        return -1;
    }
    if (from->k == T_FUNC && to->k == T_FUNC) return sig_compatible(from->sig, to->sig) ? 1 : -1;
    if (from->k == T_HANDLE && to->k == T_HANDLE) return 0;
    if (from->k == T_VOICE && to->k == T_VOICE) return 0;
    return -1;
}

static bool sig_compatible(FuncSig *from, FuncSig *to)
{
    if (from->n != to->n) return false;
    if (to->ret->k == T_VOID) { /* any result can be dropped */ }
    else if (conv_cost(from->ret, to->ret, NULL) < 0) return false;
    for (int i = 0; i < from->n; i++)
        if (conv_cost(to->params[i], from->params[i], NULL) < 0) return false;
    return true;
}

static Code *conv_node(C *c, Code *e, Type *to, EvalFn f, int k)
{
    Code *r = code(c, e->pos, to);
    r->a = e;
    r->ev = f;
    r->off2 = k;
    return fold(c, r);
}

/* Convert e to type `to` (implicitly, or explicitly in a cast). */
static char bad_marker;                        /* bad(): an expression that already failed */

static Code *conv(C *c, Code *e, Type *to, const char *what, bool explicit_cast)
{
    if (e->p2 == &bad_marker) return e;          /* already reported: no second error about it */
    e = rv(c, e);
    Type *from = type_unconst(e->t);
    Type *t = type_unconst(to);
    if (t->k == T_F32) t = &ty_float;
    if (type_same(from, t)) return e;
    char a[96], b[96];
    if (from->k == T_NULLT) {
        if (t->k == T_PTR) { Code *r = code(c, e->pos, t); r->pv = pv_null; return r; }
        if (type_is_ref(t) || t->k == T_FUNC || t->k == T_HANDLE) { Code *r = const_int(c, e->pos, t, 0); return r; }
    }
    if (t->k == T_BOOL) {
        if (type_is_int(from)) return conv_node(c, e, t, ev_i2b, 0);
        if (type_is_float(from)) return conv_node(c, e, t, ev_f2b, 0);
        if (type_is_ref(from)) return conv_node(c, e, t, ev_ref2b, 0);
        if (from->k == T_PTR) { Code *r = code(c, e->pos, t); r->a = e; r->ev = ev_ptr_bool; return r; }
    }
    if (type_is_int(from) && type_is_int(t)) {
        /* every integer is held sign/zero-extended in 64 bits: to int it's the same value */
        if (t->k == T_INT) {
            Code *r = code(c, e->pos, t);
            r->a = e; r->ev = ev_pass; r->is_const = e->is_const; r->k = e->k;
            return r;
        }
        return conv_node(c, e, t, ev_i2i, t->k);
    }
    if (type_is_int(from) && type_is_float(t))
        return conv_node(c, e, t, from->k == T_U64 ? ev_u2f : ev_i2f, 0);
    if (type_is_float(from) && type_is_float(t)) return e;
    if (type_is_float(from) && type_is_int(t)) {
        if (!explicit_cast && e->is_const && e->k.f != floor(e->k.f))
            ERR(c, e->pos, "%g isn't a whole number: %s wants a %s (write (%s)%g to cut it)", e->k.f, what, type_str(t, b, sizeof b), type_str(t, a, sizeof a), e->k.f);
        return conv_node(c, e, t, ev_f2i, t->k);
    }
    if (from->k == T_DURATION && type_is_int(t)) return conv_node(c, e, t, ev_dur_ticks, t->k);
    if (from->k == T_DURATION && type_is_float(t)) {
        /* clock time only (250ms, 2s): the same number of seconds at any tempo */
        if (e->ev == ev_const && e->k.p && ((double *)e->k.p)[0] == 0)
            return const_float(c, e->pos, ((double *)e->k.p)[1]);
        return conv_node(c, e, t, ev_dur_secs, 0);
    }
    if (t->k == T_DURATION && type_is_num(from)) {
        Code *r = code(c, e->pos, t);
        r->a = e;
        r->ev = type_is_int(from) ? ev_ticks2dur : ev_secs2dur;
        r->off = temp(c, t);
        return r;
    }
    if (conv_cost(from, t, e) >= 0 && (from->k == T_PTR || from->k == T_FUNC || from->k == T_HANDLE || from->k == T_VOICE)) {
        Code *r = code(c, e->pos, t);
        r->a = e;
        if (from->k == T_PTR) r->pv = pv_pass; else { r->ev = ev_pass; r->k = e->k; r->is_const = e->is_const; r->op = e->op; r->p = e->p; }
        r->owned = e->owned;
        return r;
    }
    ERR(c, e->pos, "%s wants a %s, but this is a %s", what, type_str(t, a, sizeof a), type_str(from, b, sizeof b));
    Code *r = code(c, e->pos, t);
    r->ev = ev_const;
    if (t->k == T_PTR) r->pv = pv_null;
    if (is_agg(t)) { r->ev = ev_lagg; r->off = temp(c, t); }
    return r;
}

/* ------------------------------------------------------------------ */
/*  Resolving written types                                            */
/* ------------------------------------------------------------------ */

static Type *resolve(C *c, TypeSyn *ts);
static Code *expr(C *c, Ast *a);
static int64_t const_expr(C *c, Ast *a, const char *what);

static Type *define_struct(C *c, AstStruct *s)
{
    Type *t = NULL;
    if (s->name) {
        Sym *old = map_get(c->g, s->name);
        if (old && old->k == SYM_TYPE && old->t->k == T_STRUCT && old->t->opaque) t = old->t;
        else if (old) { ERR(c, s->pos, "%s is already defined", s->name); }
    }
    if (!t) {
        t = new_type();
        t->k = T_STRUCT;
        t->name = s->name ? s->name : "struct";
        if (s->name) {
            Sym *sy = sym_new(c, SYM_TYPE, s->name, s->pos);
            sy->t = t;
            map_put(c->g, sy);
        }
    }
    t->opaque = false;
    t->nfields = s->n;
    t->fields = calloc((size_t)(s->n ? s->n : 1), sizeof *t->fields);
    for (int i = 0; i < s->n; i++) {
        t->fields[i].name = s->f[i].name;
        t->fields[i].t = resolve(c, s->f[i].ts);
        Type *ft = t->fields[i].t;
        if (ft->k == T_ARRAY && ft->len < 0) ERR(c, s->f[i].pos, "field %s needs a size: [n]", s->f[i].name);
        if (ft->k == T_VOICE) ERR(c, s->f[i].pos, "a voice can't be kept in a struct (it only exists while the note plays)");
        for (int j = 0; j < i; j++)
            if (s->f[i].name && t->fields[j].name && !strcmp(t->fields[j].name, s->f[i].name))
                ERR(c, s->f[i].pos, "%s is already a field of this struct", s->f[i].name);
    }
    type_layout_struct(t);
    if (c->in_prelude) t->cstruct = true;
    if (s->name && !strcmp(s->name, "voice_state")) ty_voice.base = t;
    return t;
}

static Type *define_enum(C *c, AstEnum *e)
{
    Type *t = new_type();
    t->k = T_ENUM;
    t->size = t->align = 4;
    t->name = e->name ? e->name : "int";
    if (e->name) {
        Sym *sy = sym_new(c, SYM_TYPE, e->name, e->pos);
        sy->t = t;
        map_put(c->g, sy);
    }
    int64_t v = 0;
    for (int i = 0; i < e->n; i++) {
        if (e->items[i].value) v = const_expr(c, e->items[i].value, "an enum value");
        if (map_get(c->g, e->items[i].name)) ERR(c, e->items[i].pos, "%s is already defined", e->items[i].name);
        Sym *s = sym_new(c, SYM_CONST, e->items[i].name, e->items[i].pos);
        s->t = t;
        s->v.i = v;
        map_put(c->g, s);
        v++;
    }
    return t;
}

static Type *base_named(C *c, const char *n, Pos pos)
{
    static const struct { const char *n; Type *t; } prims[] = {
        { "void", &ty_void }, { "bool", &ty_bool }, { "_Bool", &ty_bool }, { "int", &ty_int },
        { "long", &ty_int }, { "float", &ty_float }, { "double", &ty_float }, { "char", &ty_i8 },
        { "short", &ty_i16 }, { "int8_t", &ty_i8 }, { "uint8_t", &ty_u8 }, { "int16_t", &ty_i16 },
        { "uint16_t", &ty_u16 }, { "int32_t", &ty_i32 }, { "uint32_t", &ty_u32 }, { "int64_t", &ty_int },
        { "uint64_t", &ty_u64 }, { "size_t", &ty_int }, { "float32", &ty_f32 }, { "note", &ty_note },
        { "duration", &ty_duration }, { "string", &ty_string }, { "part", &ty_part }, { "sound", &ty_sound },
        { "voice", &ty_voice }, { "handle", &ty_handle }, { "ticks", &ty_int }, { "seconds", &ty_float },
    };
    for (size_t i = 0; i < sizeof prims / sizeof prims[0]; i++) if (!strcmp(prims[i].n, n)) return prims[i].t;
    Sym *s = map_get(c->g, n);
    if (s && s->k == SYM_TYPE) return s->t;
    if (!s) {
        /* struct name used before its definition (pointers to it) */
        Type *t = new_type();
        t->k = T_STRUCT;
        t->name = n;
        t->opaque = true;
        t->align = 1;
        Sym *sy = sym_new(c, SYM_TYPE, n, pos);
        sy->t = t;
        map_put(c->g, sy);
        return t;
    }
    ERR(c, pos, "%s isn't a type", n);
    return &ty_int;
}

static Type *resolve(C *c, TypeSyn *ts)
{
    if (ts->is_fn) {
        Type *ret = resolve(c, ts->fret);
        Type *ps[32];
        int n = ts->nfparams < 32 ? ts->nfparams : 32;
        for (int i = 0; i < n; i++) ps[i] = resolve(c, ts->fparams[i].ts);
        return type_func(ret, ps, n, false);
    }
    Type *t;
    int ptr = ts->ptr;
    if (ts->sdef) t = define_struct(c, ts->sdef);
    else if (ts->edef) t = define_enum(c, ts->edef);
    else if (ts->name && !strcmp(ts->name, "char") && ptr > 0) { t = &ty_string; ptr--; }
    else t = base_named(c, ts->name ? ts->name : "int", ts->pos);
    if (ts->is_const && !ts->ptr) t = type_const(t);
    for (int i = 0; i < ptr; i++) {
        if (t->k == T_VOICE) { ERR(c, ts->pos, "a voice is already a reference: write voice v"); break; }
        t = type_ptr(i == 0 && ts->is_const ? type_const(t) : t);
    }
    for (int i = ts->ndims - 1; i >= 0; i--) {
        int len = -1;
        if (ts->dims[i]) {
            int64_t n = const_expr(c, ts->dims[i], "an array size");
            if (n <= 0 || n > (1 << 24)) { ERR(c, ts->dims[i]->pos, "an array size must be 1 .. 16777216"); n = 1; }
            len = (int)n;
        } else if (i != 0) ERR(c, ts->pos, "only the first array dimension may be left out");
        t = type_array(t, len);
    }
    return t;
}

/* ------------------------------------------------------------------ */
/*  Expressions                                                        */
/* ------------------------------------------------------------------ */

static int64_t const_expr(C *c, Ast *a, const char *what)
{
    Code *k = expr(c, a);
    k = rv(c, k);
    if (k->is_const && type_is_int(k->t)) return k->k.i;
    if (k->is_const && type_is_float(k->t) && k->k.f == floor(k->k.f)) return (int64_t)k->k.f;
    ERR(c, a->pos, "%s must be a whole number known before the program runs", what);
    return 1;
}

static Code *bad(C *c, Pos pos)
{
    Code *k = const_int(c, pos, &ty_int, 0);
    k->is_const = false;
    k->p2 = &bad_marker;
    return k;
}

static Code *ident(C *c, Ast *a)
{
    Sym *s = lookup(c, a->name);
    if (!s) {
        ERR(c, a->pos, "%s isn't defined", a->name);
        return bad(c, a->pos);
    }
    Code *k;
    switch (s->k) {
    case SYM_CONST:
        if (s->code) return s->code;
        k = code(c, a->pos, s->t);
        k->ev = ev_const;
        k->k = s->v;
        k->is_const = true;
        return k;
    case SYM_GLOBAL:
        k = code(c, a->pos, s->t);
        k->ad = ad_global;
        k->p = s->addr;
        place(k);
        k->is_const = false;
        if (s->is_const) k->t = type_const(s->t);
        return k;
    case SYM_LOCAL:
        k = code(c, a->pos, s->t);
        if (s->keep) { k->ad = ad_keep; k->off = s->off; k->off2 = s->keep_slot; }
        else if (s->box_off >= 0) { k->ad = ad_box; k->off = s->box_off; }
        else { k->ad = ad_local; k->off = s->off; }
        place(k);
        return k;
    case SYM_FUNC:
        k = code(c, a->pos, NULL);
        k->p = s->f;
        k->ev = ev_const;
        k->k.p = s->f;
        /* type: the only overload's; resolved at the call otherwise */
        k->t = s->f->next_overload ? &ty_void : type_func(s->f->sig->ret, s->f->sig->params, s->f->sig->n, s->f->sig->variadic);
        k->op = 'F';                            /* a function name */
        return k;
    case SYM_TYPE:
        ERR(c, a->pos, "%s is a type, not a value", a->name);
        return bad(c, a->pos);
    }
    return bad(c, a->pos);
}

/* the type both sides of a numeric operation work in */
static Type *arith_type(Code *a, Code *b)
{
    Type *x = type_unconst(a->t), *y = type_unconst(b->t);
    if (type_is_float(x) || type_is_float(y)) return &ty_float;
    if (x->k == y->k && x->k != T_ENUM && x->k != T_BOOL && x->k != T_NOTE) return x;
    /* a sized type with a constant keeps its width (x * 2654435761u wraps at 32 bits) */
    bool sx = x->k != T_INT && x->k != T_ENUM && x->k != T_BOOL && x->k != T_NOTE;
    bool sy = y->k != T_INT && y->k != T_ENUM && y->k != T_BOOL && y->k != T_NOTE;
    if (sx && b->is_const) return x;
    if (sy && a->is_const) return y;
    return &ty_int;
}

static Code *call_named(C *c, Pos pos, const char *name, Code **args, int n, bool quiet);

static Code *binop(C *c, Pos pos, int op, Code *a, Code *b)
{
    a = rv(c, a);
    b = rv(c, b);
    Type *ta = type_unconst(a->t), *tb = type_unconst(b->t);
    char x1[96], x2[96];
    bool cmp = op == '<' || op == '>' || op == P_LE || op == P_GE || op == P_EQ || op == P_NE;

    /* durations */
    if (ta->k == T_DURATION || tb->k == T_DURATION) {
        Code *k = code(c, pos, &ty_duration);
        k->op = op;
        if (ta->k == T_DURATION && tb->k == T_DURATION) {
            if (op == '+' || op == '-') { k->a = a; k->b = b; k->ev = ev_dur_add; k->off = temp(c, &ty_duration); return k; }
            if (op == '/') { k->t = &ty_float; k->a = a; k->b = b; k->ev = ev_dur_div; return k; }
            if (cmp) { k->t = &ty_bool; k->a = a; k->b = b; k->ev = ev_dur_cmp; return k; }
        } else {
            Code *d = ta->k == T_DURATION ? a : b, *nn = ta->k == T_DURATION ? b : a;
            Type *tn = type_unconst(nn->t);
            if ((op == '*' && type_is_num(tn)) || (op == '/' && d == a && type_is_num(tn))) {
                k->a = d; k->b = conv(c, nn, &ty_float, "scaling a duration", false);
                k->ev = ev_dur_scale; k->off = temp(c, &ty_duration);
                return k;
            }
            if ((op == '+' || op == '-' || cmp) && type_is_int(tn)) {
                Code *nd = conv(c, nn, &ty_duration, "a duration sum", false);   /* ints count ticks */
                return binop(c, pos, op, d == a ? d : nd, d == a ? nd : d);
            }
            if ((op == '+' || op == '-') && type_is_float(tn))
                ERR(c, pos, "adding a plain number to a duration: say what it is (0.5b, 250ms, 2s)");
        }
        ERR(c, pos, "can't use '%s' between a %s and a %s", op < 256 ? (char[]){ (char)op, 0 } : "op",
            type_str(ta, x1, sizeof x1), type_str(tb, x2, sizeof x2));
        return bad(c, pos);
    }

    /* notes: note +- int -> note, note - note -> int */
    if (ta->k == T_NOTE && tb->k == T_NOTE && op == '-') {
        Code *k = code(c, pos, &ty_int);
        k->a = conv(c, a, &ty_int, "", false); k->b = conv(c, b, &ty_int, "", false);
        k->ev = ev_sub_i;
        return fold(c, k);
    }
    if ((ta->k == T_NOTE && type_is_int(tb) && tb->k != T_NOTE) || (tb->k == T_NOTE && type_is_int(ta) && ta->k != T_NOTE && op == '+')) {
        if (op == '+' || op == '-') {
            Code *k = code(c, pos, &ty_note);
            k->a = conv(c, a, &ty_int, "", false); k->b = conv(c, b, &ty_int, "", false);
            k->op = op; k->off2 = T_NOTE;
            k->ev = ev_arith;
            return fold(c, k);
        }
    }

    /* pointers: only == and != */
    if ((ta->k == T_PTR || ta->k == T_NULLT) && (tb->k == T_PTR || tb->k == T_NULLT) && ta->k != tb->k + 0 * 0) { }
    if (ta->k == T_PTR || tb->k == T_PTR) {
        if (op == P_EQ || op == P_NE) {
            Code *k = code(c, pos, &ty_bool);
            k->a = ta->k == T_PTR ? a : conv(c, a, tb, "", false);
            k->b = tb->k == T_PTR ? b : conv(c, b, ta, "", false);
            k->op = op;
            k->ev = ev_ptr_eq;
            return k;
        }
        ERR(c, pos, "pointers can only be compared with == and != (no pointer arithmetic in Cm7)");
        return bad(c, pos);
    }

    if (type_is_num(ta) && type_is_num(tb)) {
        bool bit = op == '&' || op == '|' || op == '^' || op == P_SHL || op == P_SHR || op == '%';
        Type *t = arith_type(a, b);
        if (bit && type_is_float(t) && op != '%') {
            ERR(c, pos, "'%s' works on whole numbers, not floats", op == P_SHL ? "<<" : op == P_SHR ? ">>" : (char[]){ (char)op, 0 });
            return bad(c, pos);
        }
        if (op == P_SHL || op == P_SHR) t = (type_unconst(a->t)->k == T_BOOL || type_unconst(a->t)->k == T_ENUM || type_unconst(a->t)->k == T_NOTE) ? &ty_int : type_unconst(a->t);
        Code *ca = conv(c, a, t, "", false);
        Code *cb = (op == P_SHL || op == P_SHR) ? conv(c, b, &ty_int, "", false) : conv(c, b, t, "", false);
        Code *k = code(c, pos, cmp ? &ty_bool : t);
        k->a = ca; k->b = cb; k->op = op; k->off2 = t->k;
        if (cmp) {
            k->ev = ev_cmp;
            if (t->k == T_FLOAT || t->k == T_INT) {
                bool fl = t->k == T_FLOAT, kb = cb->is_const;
                static EvalFn const tab[6][4] = {
                    { ev_lt_f, ev_lt_i, ev_lt_fk, ev_lt_ik }, { ev_gt_f, ev_gt_i, ev_gt_fk, ev_gt_ik },
                    { ev_le_f, ev_le_i, ev_le_fk, ev_le_ik }, { ev_ge_f, ev_ge_i, ev_ge_fk, ev_ge_ik },
                    { ev_eq_f, ev_eq_i, ev_eq_fk, ev_eq_ik }, { ev_ne_f, ev_ne_i, ev_ne_fk, ev_ne_ik },
                };
                int row = op == '<' ? 0 : op == '>' ? 1 : op == P_LE ? 2 : op == P_GE ? 3 : op == P_EQ ? 4 : 5;
                k->ev = tab[row][(fl ? 0 : 1) + (kb ? 2 : 0)];
            }
            if (t->k == T_U8 || t->k == T_U16 || t->k == T_U32 || t->k == T_I8 || t->k == T_I16 || t->k == T_I32) k->off2 = T_INT;
            return fold(c, k);
        }
        if (t->k == T_INT) {
            switch (op) {
            case '+': k->ev = ev_add_i; break;
            case '-': k->ev = ev_sub_i; break;
            case '*': k->ev = ev_mul_i; break;
            case '/': k->ev = ev_div_i; break;
            case '%': k->ev = ev_mod_i; break;
            default: k->ev = ev_arith; break;
            }
        } else if (t->k == T_FLOAT) {
            switch (op) {
            case '+': k->ev = ev_add_f; break;
            case '-': k->ev = ev_sub_f; break;
            case '*': k->ev = ev_mul_f; break;
            case '/': k->ev = ev_div_f; break;
            default: k->ev = ev_arith; break;
            }
            Code *folded = fold(c, k);
            if (folded != k || op == '%') return folded;
            /* fused forms: a local or a constant on either side */
            bool la = ca->ev == ev_lload_f64, lb = cb->ev == ev_lload_f64;
            bool ka = ca->is_const, kb = cb->is_const;
            int form = la && kb ? 0 : ka && lb ? 1 : la && lb ? 2 : kb ? 3 : ka ? 4 : la ? 5 : lb ? 6 : -1;
            if (form >= 0) {
                static EvalFn const fused[4][7] = {
                    { ev_addf_lk, ev_addf_kl, ev_addf_ll, ev_addf_xk, ev_addf_kx, ev_addf_lx, ev_addf_xl },
                    { ev_subf_lk, ev_subf_kl, ev_subf_ll, ev_subf_xk, ev_subf_kx, ev_subf_lx, ev_subf_xl },
                    { ev_mulf_lk, ev_mulf_kl, ev_mulf_ll, ev_mulf_xk, ev_mulf_kx, ev_mulf_lx, ev_mulf_xl },
                    { ev_divf_lk, ev_divf_kl, ev_divf_ll, ev_divf_xk, ev_divf_kx, ev_divf_lx, ev_divf_xl },
                };
                int row = op == '+' ? 0 : op == '-' ? 1 : op == '*' ? 2 : 3;
                k->ev = fused[row][form];
            }
            return k;
        } else if (t->k == T_U32 && !cmp) {
            switch (op) {
            case '+': k->ev = ev_u32_add; break;
            case '-': k->ev = ev_u32_sub; break;
            case '*': k->ev = ev_u32_mul; break;
            case '^': k->ev = ev_u32_xor; break;
            case '&': k->ev = ev_u32_and; break;
            case '|': k->ev = ev_u32_or; break;
            case P_SHL: k->ev = ev_u32_shl; break;
            case P_SHR: k->ev = ev_u32_shr; break;
            default: k->ev = ev_arith; break;
            }
        } else k->ev = ev_arith;
        return fold(c, k);
    }

    /* strings and other values: == != */
    if (cmp && (op == P_EQ || op == P_NE) && ((type_is_ref(ta) && (type_same(ta, tb) || tb->k == T_NULLT))
        || (ta->k == T_FUNC && (tb->k == T_FUNC || tb->k == T_NULLT)) || (ta->k == T_HANDLE && tb->k == T_HANDLE))) {
        if (ta->k == T_PART || ta->k == T_SOUND) {
            /* identity of the object: same value */
        }
        Code *k = code(c, pos, &ty_bool);
        k->a = a;
        k->b = conv(c, b, ta, "", false);
        k->op = op;
        k->off2 = ta->k == T_STRING ? T_STRING : T_FUNC;
        k->ev = ev_cmp;
        return k;
    }
    if (cmp && ta->k == T_STRING && tb->k == T_STRING) {
        Code *k = code(c, pos, &ty_bool);
        k->a = a; k->b = b; k->op = op; k->off2 = T_STRING; k->ev = ev_cmp;
        return k;
    }

    /* operator overloads from the library (chord + 2, sound * sound ...) or the program */
    char name[16];
    const char *ops = op == P_SHL ? "<<" : op == P_SHR ? ">>" : op == P_EQ ? "==" : op == P_NE ? "!=" : op == P_LE ? "<=" : op == P_GE ? ">=" : NULL;
    if (ops) snprintf(name, sizeof name, "operator%s", ops);
    else snprintf(name, sizeof name, "operator%c", (char)op);
    Code *args[2] = { a, b };
    Code *k = call_named(c, pos, name, args, 2, true);
    if (k) return k;
    ERR(c, pos, "can't use '%s' between a %s and a %s", name + 8, type_str(ta, x1, sizeof x1), type_str(tb, x2, sizeof x2));
    if (type_unconst(ta)->k == T_STRUCT && type_unconst(tb)->k == T_STRUCT && ta->name && !strcmp(type_unconst(ta)->name, "chord")
        && tb->name && !strcmp(type_unconst(tb)->name, "chord"))
        ERR(c, pos, "  (a chord moves by a number of steps: c + 2; turn(c, 2) gives the turned chord itself; "
                    "to play two chords together, chord_add() the notes of one to the other)");
    return bad(c, pos);
}

static Code *to_bool(C *c, Code *e, const char *what)
{
    e = rv(c, e);
    if (type_unconst(e->t)->k == T_BOOL) return e;
    if (e->t->k == T_STRUCT || e->t->k == T_DURATION) {
        char b[96];
        ERR(c, e->pos, "%s must be true or false, but this is a %s", what, type_str(e->t, b, sizeof b));
        return bad(c, e->pos);
    }
    return conv(c, e, &ty_bool, what, false);
}

static Code *addr_of(C *c, Code *k, Pos pos)
{
    if (k->op == 'F' && k->t && k->t->k == T_FUNC) return k;   /* &function */
    if (!k->lvalue || !k->ad) {
        ERR(c, pos, "& needs a variable, a field or an element (this is a temporary value)");
        return bad(c, pos);
    }
    if (k->ad == ad_local) {
        /* not boxed: only possible when escape analysis missed it */
        ERR(c, pos, "internal: address of an unboxed local");
    }
    if (k->ad == ad_keep) { ERR(c, pos, "a keep variable can't be pointed at"); return bad(c, pos); }
    Code *r = code(c, pos, type_ptr(k->t));
    r->a = k;
    r->pv = pv_addr;
    return r;
}

/* fields of the engine objects part and sound */
static Code *obj_member(C *c, Code *base, const char *name, Pos pos)
{
    Type *bt = type_unconst(base->t);
    struct { const char *n; Type *t; int off; } pf[] = {
        { "count", &ty_u32, offsetof(part, count) }, { "length", &ty_u32, offsetof(part, length) },
    }, sf[] = {
        { "frames", &ty_u32, offsetof(sound, frames) }, { "length", &ty_u32, offsetof(sound, length) },
    };
    int nf = 2;
    for (int i = 0; i < nf; i++) {
        const char *fn = bt->k == T_PART ? pf[i].n : sf[i].n;
        if (strcmp(fn, name)) continue;
        Code *k = code(c, pos, bt->k == T_PART ? pf[i].t : sf[i].t);
        k->a = base;
        k->off = bt->k == T_PART ? pf[i].off : sf[i].off;
        k->ev = ev_objfield;
        if (base->lvalue && base->ad) {
            k->ad = ad_objfield;
            k->op = bt->k == T_PART ? OBJ_PART : OBJ_SOUND;
            k->lvalue = true;
        }
        return k;
    }
    ERR(c, pos, "a %s has no field %s (%s)", bt->name, name,
        bt->k == T_PART ? "count, length, events[i]" : "frames, length, l[i], r[i]");
    return bad(c, pos);
}

static Field *find_field(Type *t, const char *name)
{
    for (int i = 0; i < t->nfields; i++) if (t->fields[i].name && !strcmp(t->fields[i].name, name)) return &t->fields[i];
    return NULL;
}

static Code *member(C *c, Ast *a)
{
    Code *base = expr(c, a->a);
    Type *bt = type_unconst(base->t);
    char b[96];
    if (a->k == A_ARROW) {
        if (bt->k == T_VOICE) {
            Type *vs = ty_voice.base;
            Field *f = vs ? find_field(vs, a->name) : NULL;
            if (!f) { ERR(c, a->pos, "a voice has no field %s", a->name); return bad(c, a->pos); }
            Code *k = code(c, a->pos, f->t);
            k->a = rv(c, base);
            k->off = f->off;
            k->ad = ad_vmember;
            return place(k);
        }
        if (bt->k != T_PTR) {
            ERR(c, a->pos, "-> follows a pointer, but this is a %s%s", type_str(bt, b, sizeof b), bt->k == T_STRUCT ? " (use .)" : "");
            return bad(c, a->pos);
        }
        if (type_unconst(bt->base)->k == T_PART || type_unconst(bt->base)->k == T_SOUND) {
            Code *d = code(c, a->pos, bt->base);
            d->a = rv(c, base);
            d->ad = ad_deref;
            place(d);
            return obj_member(c, d, a->name, a->pos);
        }
        Type *st = type_unconst(bt->base);
        if (st->k != T_STRUCT || st->opaque) { ERR(c, a->pos, "-> needs a pointer to a struct"); return bad(c, a->pos); }
        Field *f = find_field(st, a->name);
        if (!f) { ERR(c, a->pos, "%s has no field %s", st->name, a->name); return bad(c, a->pos); }
        Code *k = code(c, a->pos, bt->base->is_const ? type_const(f->t) : f->t);
        k->a = rv(c, base);
        k->off = f->off;
        k->p = (void *)a->name;
        k->ad = ad_arrow;
        return place(k);
    }
    if (bt->k == T_PART || bt->k == T_SOUND) return obj_member(c, base, a->name, a->pos);
    if (bt->k == T_PTR && type_unconst(bt->base)->k == T_STRUCT) {
        ERR(c, a->pos, "%s is a pointer: use -> to reach its fields", type_str(bt, b, sizeof b));
        return bad(c, a->pos);
    }
    if (bt->k != T_STRUCT) {
        ERR(c, a->pos, "a %s has no fields", type_str(bt, b, sizeof b));
        return bad(c, a->pos);
    }
    Field *f = find_field(bt, a->name);
    if (!f) { ERR(c, a->pos, "%s has no field %s", bt->name, a->name); return bad(c, a->pos); }
    Type *ft = base->t->is_const ? type_const(f->t) : f->t;
    if (base->lvalue && base->ad) {
        Code *k = code(c, a->pos, ft);
        if (base->ad == ad_local || base->ad == ad_keep) {      /* fold: one offset */
            k->ad = base->ad;
            k->off = base->off + f->off;
            k->off2 = base->off2;
            return place(k);
        }
        if (base->ad == ad_global) {
            k->ad = ad_global;
            k->p = (unsigned char *)base->p + f->off;
            return place(k);
        }
        k->a = base;
        k->off = f->off;
        k->ad = ad_member;
        return place(k);
    }
    if (base->owned && bt->has_refs) {
        Code *k = code(c, a->pos, ft);
        k->a = base;
        k->off = f->off;
        k->ev = ev_tmember;
        k->owned = ft->has_refs;
        if (!type_is_scalar(ft)) k->off2 = temp(c, ft);
        return k;
    }
    Code *k = code(c, a->pos, ft);
    k->a = base;
    k->off = f->off;
    k->ad = ad_rmember;
    place(k);
    k->lvalue = false;
    return k;
}

static Code *index_expr(C *c, Ast *a)
{
    /* part.events[i], sound.l[i] / .r[i] */
    if (a->a->k == A_MEMBER || a->a->k == A_ARROW) {
        Code *base0 = NULL;
        Type *bt0 = NULL;
        const char *fld = a->a->name;
        if (fld && (!strcmp(fld, "events") || !strcmp(fld, "l") || !strcmp(fld, "r"))) {
            base0 = expr(c, a->a->a);
            bt0 = type_unconst(base0->t);
            if (a->a->k == A_ARROW && bt0->k == T_PTR) {
                Code *d = code(c, a->pos, bt0->base);
                d->a = rv(c, base0);
                d->ad = ad_deref;
                place(d);
                base0 = d;
                bt0 = type_unconst(d->t);
            } else if (a->a->k == A_ARROW) bt0 = NULL;
        }
        if (bt0 && (bt0->k == T_PART || bt0->k == T_SOUND)) {
            if (!base0->lvalue || !base0->ad) { ERR(c, a->pos, "put the %s in a variable to index it", bt0->name); return bad(c, a->pos); }
            bool is_events = !strcmp(fld, "events");
            if (is_events != (bt0->k == T_PART)) { ERR(c, a->pos, "a %s has no %s", bt0->name, fld); return bad(c, a->pos); }
            Type *et;
            if (is_events) {
                Sym *s = map_get(c->g, "note_event");
                et = s && s->k == SYM_TYPE ? s->t : &ty_int;
            } else et = &ty_f32;
            Code *k = code(c, a->pos, et);
            k->a = base0;
            k->b = conv(c, expr(c, a->b), &ty_int, "an index", false);
            k->ad = is_events ? ad_event : ad_sample;
            k->off = !strcmp(fld, "r");
            k->op = 1;                          /* places may be written: unshare */
            return place(k);
        }
    }
    Code *base = expr(c, a->a);
    Code *idx = conv(c, expr(c, a->b), &ty_int, "an index", false);
    Type *bt = type_unconst(base->t);
    char b[96];
    if (bt->k == T_ARRAY) {
        Code *k = code(c, a->pos, base->t->is_const ? type_const(bt->base) : bt->base);
        k->a = base;
        k->b = idx;
        k->off = bt->base->size;
        if (idx->is_const && (idx->k.i < 0 || idx->k.i >= bt->len))
            ERR(c, a->pos, "index %lld is outside the array (0 .. %d)", (long long)idx->k.i, bt->len - 1);
        k->ad = (base->lvalue && base->ad) ? ad_index : ad_rindex;
        if (idx->is_const && idx->k.i >= 0 && idx->k.i < bt->len) {
            if (base->ad == ad_local || base->ad == ad_keep) {
                k->ad = base->ad; k->off = base->off + idx->k.i * bt->base->size; k->off2 = base->off2;
                k->a = k->b = NULL;
            } else if (base->ad == ad_global) {
                k->ad = ad_global; k->p = (unsigned char *)base->p + idx->k.i * bt->base->size;
                k->a = k->b = NULL;
            } else if (base->lvalue && base->ad) {
                k->ad = ad_member; k->off = idx->k.i * bt->base->size; k->b = NULL;   /* a[i][2]: a field-like step */
            }
        } else if (base->ad == ad_local) {
            k->ad = ad_lindex; k->off2 = base->off; k->k.i = bt->len; k->a = NULL;
        } else if (base->ad == ad_global) {
            k->ad = ad_gindex; k->p = base->p; k->k.i = bt->len; k->a = NULL;
        }
        place(k);
        if (k->ad == ad_rindex) k->lvalue = false;
        return k;
    }
    if (bt->k == T_PTR) {
        Code *k = code(c, a->pos, bt->base);
        k->a = rv(c, base);
        k->b = idx;
        k->off = bt->base->size;
        k->ad = ad_pindex;
        return place(k);
    }
    if (bt->k == T_STRING) {
        Code *k = code(c, a->pos, &ty_i8);
        k->a = rv(c, base);
        k->b = idx;
        k->ev = ev_strindex;
        return k;
    }
    ERR(c, a->pos, "a %s can't be indexed", type_str(bt, b, sizeof b));
    return bad(c, a->pos);
}

/* ---- initialisers -------------------------------------------------- */

typedef struct { Code **v; int n, cap; } CodeVec;
static void cpush(CodeVec *v, Code *k)
{
    if (v->n == v->cap) { v->cap = v->cap ? v->cap * 2 : 16; v->v = realloc(v->v, (size_t)v->cap * sizeof *v->v); }
    v->v[v->n++] = k;
}

static void init_into(C *c, Type *t, Ast *init, int base, CodeVec *items);

/* item i's designator (.field or [index]); the parser keeps a chain, the first counts */
static Desig *desig_of(Ast *init, int i)
{
    return init->ndesig[i] ? ((Desig **)(void *)init->desig[i])[0] : NULL;
}

static void init_value(C *c, Type *t, Ast *e, int off, CodeVec *items)
{
    if (e->k == A_INIT) { init_into(c, t, e, off, items); return; }
    if (t->k == T_ARRAY && type_unconst(t->base)->k == T_I8 && e->k == A_STRING) {
        /* char a[8] = "text" */
        for (int i = 0; i < t->len && i < (int)e->ival; i++) {
            Code *k = const_int(c, e->pos, &ty_i8, (unsigned char)e->name[i]);
            k->off2 = off + i;
            cpush(items, k);
        }
        return;
    }
    Code *k = conv(c, expr(c, e), t, "this initialiser", false);
    k = owned(c, k);
    Code *w = code(c, e->pos, type_unconst(t));
    *w = *k;
    w->t = type_unconst(t);
    w->off2 = off;
    /* ev_build reads items via init_from(it, it->t, m + it->off2) */
    if (t->k == T_F32) w->t = &ty_f32;
    cpush(items, w);
}

static void init_into(C *c, Type *t, Ast *init, int base, CodeVec *items)
{
    t = type_unconst(t);
    char b[96];
    if (t->k == T_ARRAY) {
        int idx = 0;
        for (int i = 0; i < init->n; i++) {
            if (init->ndesig[i]) {
                Desig *d = desig_of(init, i);
                if (!d->index) { ERR(c, init->list[i]->pos, "use [index] = in an array initialiser"); continue; }
                idx = (int)const_expr(c, d->index, "an array index");
            }
            if (idx < 0 || (t->len >= 0 && idx >= t->len)) { ERR(c, init->list[i]->pos, "too many values for %s", type_str(t, b, sizeof b)); break; }
            init_value(c, t->base, init->list[i], base + idx * t->base->size, items);
            idx++;
        }
        return;
    }
    if (t->k == T_STRUCT) {
        int fi = 0;
        for (int i = 0; i < init->n; i++) {
            if (init->ndesig[i]) {
                Desig *d = desig_of(init, i);
                if (!d->field) { ERR(c, init->list[i]->pos, "use .field = in a struct initialiser"); continue; }
                fi = -1;
                for (int j = 0; j < t->nfields; j++) if (t->fields[j].name && !strcmp(t->fields[j].name, d->field)) fi = j;
                if (fi < 0) { ERR(c, init->list[i]->pos, "%s has no field %s", t->name, d->field); fi = t->nfields; continue; }
            }
            if (fi >= t->nfields) { ERR(c, init->list[i]->pos, "too many values for %s", t->name); break; }
            init_value(c, t->fields[fi].t, init->list[i], base + t->fields[fi].off, items);
            fi++;
        }
        return;
    }
    if (init->n == 1 && !init->ndesig[0]) { init_value(c, t, init->list[0], base, items); return; }
    ERR(c, init->pos, "a %s is one value: no braces needed", type_str(t, b, sizeof b));
}

/* an unsized array takes its size from the initialiser */
static Type *sized_from_init(C *c, Type *t, Ast *init)
{
    if (t->k != T_ARRAY || t->len >= 0 || !init) return t;
    int n = 0;
    if (init->k == A_INIT) {
        int idx = 0;
        for (int i = 0; i < init->n; i++) {
            if (init->ndesig[i] && desig_of(init, i)->index) idx = (int)const_expr(c, desig_of(init, i)->index, "an array index");
            idx++;
            if (idx > n) n = idx;
        }
    } else if (init->k == A_STRING) n = (int)init->ival + 1;
    if (n < 1) n = 1;
    return type_array(t->base, n);
}

static Code *build(C *c, Type *t, Ast *init, int at_off)
{
    CodeVec items = { 0 };
    init_into(c, t, init, 0, &items);
    Code *k = code(c, init->pos, type_unconst(t));
    k->ev = ev_build;
    k->off = at_off >= 0 ? at_off : temp(c, t);
    k->n = items.n;
    k->list = arena_alloc(c->p, (size_t)(items.n ? items.n : 1) * sizeof *k->list);
    memcpy(k->list, items.v, (size_t)items.n * sizeof *k->list);
    free(items.v);
    k->owned = true;
    return k;
}

/* ---- calls --------------------------------------------------------- */

static Code *compile_default(C *c, Func *f, int i)
{
    Scope *saved = c->scope;
    c->scope = NULL;                            /* defaults see globals only */
    Code *k = expr(c, f->pdefaults[i]);
    c->scope = saved;
    return k;
}

static int required_params(Func *f)
{
    int n = f->sig->n;
    while (n > 0 && f->pdefaults && f->pdefaults[n - 1]) n--;
    return n;
}

/* best overload for these arguments, or NULL (with *ambiguous) */
static Func *pick(Func *first, Code **args, int n, bool *ambiguous)
{
    Func *best = NULL;
    int best_cost = 1 << 30, ties = 0;
    for (Func *f = first; f; f = f->next_overload) {
        if (n < required_params(f) || (n > f->sig->n && !f->sig->variadic)) continue;
        int cost = 0;
        for (int i = 0; i < n && i < f->sig->n; i++) {
            int k = conv_cost(args[i]->t, f->sig->params[i], args[i]);
            if (args[i]->op == 'F' && args[i]->t->k == T_VOID) {
                /* an overloaded function name as an argument: match by signature */
                k = -1;
                Type *pt = f->sig->params[i];
                if (pt->k == T_FUNC)
                    for (Func *g = args[i]->p; g; g = g->next_overload)
                        if (sig_compatible(g->sig, pt->sig)) { k = 1; break; }
            }
            if (k < 0) { cost = -1; break; }
            cost += k;
        }
        if (cost < 0) continue;
        if (cost < best_cost) { best = f; best_cost = cost; ties = 0; }
        else if (cost == best_cost) ties++;
    }
    *ambiguous = ties > 0;
    return best;
}

static void describe_args(Code **args, int n, char *buf, size_t size)
{
    size_t len = 0;
    buf[0] = 0;
    for (int i = 0; i < n && len < size; i++) {
        char b[96];
        len += (size_t)snprintf(buf + len, size - len, "%s%s", i ? ", " : "", type_str(args[i]->t, b, sizeof b));
    }
}

/* an overloaded function name used as a value for parameter type pt */
static Code *pick_func_value(C *c, Code *arg, Type *pt)
{
    if (arg->op != 'F' || arg->t->k != T_VOID || pt->k != T_FUNC) return arg;
    for (Func *g = arg->p; g; g = g->next_overload)
        if (sig_compatible(g->sig, pt->sig)) {
            Code *k = code(c, arg->pos, type_func(g->sig->ret, g->sig->params, g->sig->n, false));
            k->ev = ev_const;
            k->k.p = g;
            k->op = 'F';
            return k;
        }
    return arg;
}

static Code *make_call(C *c, Pos pos, Func *f, Code **args, int n)
{
    Type *rt = f->sig->ret;
    Code *k = code(c, pos, rt);
    int total = f->sig->n > n ? f->sig->n : n;
    k->list = arena_alloc(c->p, (size_t)(total ? total : 1) * sizeof *k->list);
    for (int i = 0; i < f->sig->n; i++) {
        Code *arg = i < n ? args[i] : compile_default(c, f, i);
        char what[96];
        snprintf(what, sizeof what, "argument %d of %s()", i + 1, f->name);
        arg = pick_func_value(c, arg, f->sig->params[i]);
        k->list[i] = conv(c, arg, f->sig->params[i], what, false);
        if (!f->native) k->list[i] = k->list[i];
    }
    for (int i = f->sig->n; i < n; i++) k->list[i] = rv(c, args[i]);   /* variadic extras */
    k->n = total;
    k->p = f;
    if (f->native) { k->ev = ev_ncall; EvalFn sh = native_shape_ev(f); if (sh) k->ev = sh; }
    else if (rt->k == T_PTR) k->pv = pv_call;
    else if (type_is_num(rt) || rt->k == T_VOID) k->ev = ev_call_simple;
    else k->ev = ev_call;
    if (f->native && f->native->intrinsic && f->native->which == 1) k->ev = ev_printf;
    if (!type_is_scalar(rt) && rt->k != T_VOID && rt->k != T_PTR) k->off = temp(c, rt);
    k->owned = rt->has_refs;
    return k;
}

/* call a named function (overloads resolved); quiet: return NULL if none fits */
static Code *call_named(C *c, Pos pos, const char *name, Code **args, int n, bool quiet)
{
    Sym *s = lookup(c, name);
    if (!s || s->k != SYM_FUNC) {
        if (quiet) return NULL;
        ERR(c, pos, "%s() isn't defined", name);
        return bad(c, pos);
    }
    for (int i = 0; i < n; i++) if (!(args[i]->op == 'F')) args[i] = rv(c, args[i]);
    bool amb;
    Func *f = pick(s->f, args, n, &amb);
    if (!f) {
        if (quiet) return NULL;
        for (int i = 0; i < n; i++)                   /* an argument already failed: said once */
            if (args[i]->p2 == &bad_marker) return bad(c, pos);
        char have[300];
        describe_args(args, n, have, sizeof have);
        if (!s->f->next_overload) {
            Func *g = s->f;
            if (n < required_params(g) || (n > g->sig->n && !g->sig->variadic)) {
                ERR(c, pos, "%s() takes %d argument%s, not %d", name, g->sig->n, g->sig->n == 1 ? "" : "s", n);
                return bad(c, pos);
            }
            return make_call(c, pos, g, args, n);  /* conv() says which argument is wrong */
        }
        ERR(c, pos, "no %s() takes (%s); there are:", name, have);
        for (Func *g = s->f; g; g = g->next_overload) {
            /* "chord turn(chord c, int32_t spots, wheel w = ...)" */
            char sig[400], t[120];
            size_t at = (size_t)snprintf(sig, sizeof sig, "%s %s(", type_str(g->sig->ret, t, sizeof t), name);
            for (int i = 0; i < g->sig->n && at < sizeof sig; i++)
                at += (size_t)snprintf(sig + at, sizeof sig - at, "%s%s%s%s%s", i ? ", " : "",
                                       type_str(g->sig->params[i], t, sizeof t),
                                       g->pnames && g->pnames[i] ? " " : "", g->pnames && g->pnames[i] ? g->pnames[i] : "",
                                       g->pdefaults && g->pdefaults[i] ? " = ..." : "");
            if (at < sizeof sig) snprintf(sig + at, sizeof sig - at, ")");
            ERR(c, g->pos, "  %s", sig);
        }
        return bad(c, pos);
    }
    if (amb && !quiet) {
        char have[300];
        describe_args(args, n, have, sizeof have);
        ERR(c, pos, "%s(%s) could mean more than one %s(): add a cast", name, have, name);
    }
    return make_call(c, pos, f, args, n);
}

static Code *call(C *c, Ast *a)
{
    Code *args[64];
    int n = a->n < 64 ? a->n : 64;
    if (a->n > 64) ERR(c, a->pos, "too many arguments");
    for (int i = 0; i < n; i++) args[i] = expr(c, a->list[i]);

    if (a->a->k == A_IDENT) {
        Sym *s = lookup(c, a->a->name);
        if (s && s->k == SYM_FUNC) return call_named(c, a->pos, a->a->name, args, n, false);
        if (!s) {
            /* len(array) */
            if (!strcmp(a->a->name, "len") && n == 1) {
                Type *t = type_unconst(args[0]->t);
                if (t->k == T_ARRAY) return const_int(c, a->pos, &ty_int, t->len);
                if (t->k == T_PART || t->k == T_SOUND) return obj_member(c, args[0], t->k == T_PART ? "count" : "frames", a->pos);
            }
            ERR(c, a->pos, "%s() isn't defined", a->a->name);
            return bad(c, a->pos);
        }
    }
    /* calling a function value */
    Code *fv = rv(c, expr(c, a->a));
    Type *ft = type_unconst(fv->t);
    if (ft->k != T_FUNC) {
        char b[96];
        ERR(c, a->pos, "this is a %s, not a function", type_str(ft, b, sizeof b));
        return bad(c, a->pos);
    }
    if (n != ft->sig->n) { ERR(c, a->pos, "this function takes %d argument%s, not %d", ft->sig->n, ft->sig->n == 1 ? "" : "s", n); return bad(c, a->pos); }
    Code *k = code(c, a->pos, ft->sig->ret);
    k->a = fv;
    k->n = n;
    k->list = arena_alloc(c->p, (size_t)(n ? n : 1) * sizeof *k->list);
    for (int i = 0; i < n; i++) k->list[i] = conv(c, args[i], ft->sig->params[i], "an argument", false);
    k->ev = ev_fcall;
    Type *rt = ft->sig->ret;
    if (!type_is_scalar(rt) && rt->k != T_VOID) k->off = temp(c, rt);
    if (rt->k == T_PTR) ERR(c, a->pos, "calling through a function value that returns a pointer isn't supported yet");
    k->owned = rt->has_refs;
    return k;
}

/* ---- assignment ------------------------------------------------------ */

static bool writable(C *c, Code *lhs, Pos pos)
{
    if (!lhs->lvalue || !lhs->ad) { ERR(c, pos, "this can't be assigned to (it isn't a variable, field or element)"); return false; }
    if (lhs->t->is_const) { ERR(c, pos, "this is const: it can't change"); return false; }
    if (lhs->t->k == T_ARRAY) { /* arrays are values: allowed */ }
    return true;
}

static int compound_op(int op)
{
    switch (op) {
    case P_ADD_EQ: return '+'; case P_SUB_EQ: return '-'; case P_MUL_EQ: return '*';
    case P_DIV_EQ: return '/'; case P_MOD_EQ: return '%'; case P_AND_EQ: return '&';
    case P_OR_EQ: return '|'; case P_XOR_EQ: return '^'; case P_SHL_EQ: return P_SHL;
    case P_SHR_EQ: return P_SHR; default: return 0;
    }
}

static Code *assign(C *c, Ast *a)
{
    Code *lhs = expr(c, a->a);
    if (!writable(c, lhs, a->pos)) return bad(c, a->pos);
    Type *t = type_unconst(lhs->t);
    int op = compound_op(a->op);
    if (op) {
        Code *rhs = rv(c, expr(c, a->b));
        if (t->k == T_DURATION) {
            Code *k = code(c, a->pos, t);
            k->a = lhs; k->op = op;
            k->b = (op == '+' || op == '-') ? conv(c, rhs, &ty_duration, "", false) : conv(c, rhs, &ty_float, "", false);
            k->ev = ev_dur_opassign;
            return k;
        }
        if (type_is_num(t) && type_is_num(rhs->t)) {
            Type *ct = arith_type(rv(c, lhs), rhs);
            if (op == P_SHL || op == P_SHR) ct = type_is_float(t) ? &ty_int : t;
            if (t->k == T_F32) ct = &ty_float;
            if (t->k == T_NOTE && type_is_int(rhs->t)) ct = &ty_int;
            if ((op == '&' || op == '|' || op == '^' || op == P_SHL || op == P_SHR) && type_is_float(ct)) {
                ERR(c, a->pos, "bit operations work on whole numbers");
                return bad(c, a->pos);
            }
            Code *k = code(c, a->pos, t);
            k->a = lhs;
            k->b = (op == P_SHL || op == P_SHR) ? conv(c, rhs, &ty_int, "", false) : conv(c, rhs, ct, "", false);
            k->op = op;
            k->off2 = ct->k == T_FLOAT ? T_FLOAT : (ct->k == T_ENUM || ct->k == T_BOOL) ? T_INT : ct->k;
            if (ct->k == T_INT && t->k != T_INT && t->k != T_U64) k->off2 = T_INT;
            k->ev = ev_opassign;
            if (lhs->ad == ad_local && t->k == T_FLOAT && (op == '+' || op == '-' || op == '*' || op == '/'))
                k->ev = ev_addassign_lf;
            if (lhs->ad == ad_local && t->k == T_INT && ct->k == T_INT && (op == '+' || op == '-'))
                k->ev = ev_addassign_li;
            if (lhs->ad == ad_local && t->k == T_U32 && type_is_int(ct))
                k->ev = ev_opassign_lu32;
            return k;
        }
        /* a op= b on other types: a = a op b (sound += sound) */
        Code *val = binop(c, a->pos, op, lhs, rhs);
        Code *lhs2 = expr(c, a->a);
        Code *k = code(c, a->pos, t);
        k->a = lhs2;
        k->b = conv(c, val, t, "", false);
        k->ev = type_is_ref(t) ? ev_assign_ref : is_agg(t) ? ev_assign_agg : ev_assign;
        return k;
    }
    Code *rhs = expr(c, a->b);
    rhs = pick_func_value(c, rhs, t);
    if (t->k == T_ARRAY && a->b->k != A_INIT) {
        Code *r = expr(c, a->b);
        if (!type_same(r->t, t)) { char b1[96], b2[96]; ERR(c, a->pos, "can't assign a %s to a %s", type_str(r->t, b1, sizeof b1), type_str(t, b2, sizeof b2)); return bad(c, a->pos); }
        Code *k = code(c, a->pos, t);
        k->a = lhs;
        k->b = r;
        k->ev = ev_assign_agg;
        return k;
    }
    Code *val = a->b->k == A_INIT ? build(c, t, a->b, -1) : conv(c, rhs, t, "this assignment", false);
    Code *k = code(c, a->pos, t);
    k->a = lhs;
    k->b = val;
    if (t->k == T_PTR) { k->pv = pv_assign; return k; }
    if (type_is_ref(t)) k->ev = ev_assign_ref;
    else if (is_agg(t)) k->ev = ev_assign_agg;
    else if (lhs->ad == ad_local && t->k == T_FLOAT) k->ev = ev_assign_lf;
    else if (lhs->ad == ad_local && (t->k == T_INT || t->k == T_U64)) k->ev = ev_assign_li;
    else k->ev = ev_assign;
    return k;
}

static Code *incdec(C *c, Ast *a)
{
    Code *lhs = expr(c, a->a);
    if (!writable(c, lhs, a->pos)) return bad(c, a->pos);
    Type *t = type_unconst(lhs->t);
    if (!type_is_num(t) || t->k == T_BOOL) {
        char b[96];
        ERR(c, a->pos, "%s can't be used on a %s%s", a->op == P_INC ? "++" : "--", type_str(t, b, sizeof b),
            t->k == T_PTR ? " (no pointer arithmetic in Cm7: use an index)" : "");
        return bad(c, a->pos);
    }
    Code *k = code(c, a->pos, t);
    k->a = lhs;
    k->k.i = a->op == P_INC ? 1 : -1;
    k->op = a->k == A_POSTINC;
    k->ev = ev_incdec;
    if (lhs->ad == ad_local && t->k == T_INT) k->ev = ev_inc_li;
    return k;
}

/* ---- the expression switch ----------------------------------------- */

static Code *string_lit(C *c, Ast *a)
{
    Program *p = c->p;
    Obj *o = obj_string(a->name, (size_t)a->ival);
    o->rc = -1;                                  /* static */
    if (p->nstatics == p->capstatics) {
        p->capstatics = p->capstatics ? p->capstatics * 2 : 64;
        p->statics = realloc(p->statics, (size_t)p->capstatics * sizeof *p->statics);
    }
    p->statics[p->nstatics++] = o;
    Code *k = code(c, a->pos, &ty_string);
    k->ev = ev_const;
    k->k.p = o;
    return k;
}

static Code *expr(C *c, Ast *a)
{
    Code *k;
    char b1[96];
    switch (a->k) {
    case A_INT:
        if (a->unit == U_HZ || a->unit == U_BPM) return const_float(c, a->pos, (double)a->ival);
        return const_int(c, a->pos, &ty_int, a->ival);
    case A_FLOAT:
        return const_float(c, a->pos, a->fval);
    case A_CHAR:
        return const_int(c, a->pos, &ty_int, a->ival);
    case A_BOOL:
        return const_int(c, a->pos, &ty_bool, a->ival);
    case A_NOTE:
        return const_int(c, a->pos, &ty_note, a->ival);
    case A_NULL: {
        k = code(c, a->pos, &ty_nullt);
        k->ev = ev_const;
        k->pv = pv_null;
        k->is_const = true;
        return k;
    }
    case A_DUR: {
        double beats = 0, secs = 0;
        switch (a->unit) {
        case U_BEATS: beats = a->fval; break;
        case U_BARS: beats = a->fval * 4; break;
        case U_MS: secs = a->fval / 1000.0; break;
        default: secs = a->fval; break;
        }
        double *mem = arena_alloc(c->p, 16);
        mem[0] = beats;
        mem[1] = secs;
        k = code(c, a->pos, &ty_duration);
        k->ev = ev_const;
        k->k.p = mem;
        return k;
    }
    case A_STRING:
        return string_lit(c, a);
    case A_IDENT:
        return ident(c, a);
    case A_UNARY: {
        Code *e = rv(c, expr(c, a->a));
        Type *t = type_unconst(e->t);
        if (a->op == '!') {
            k = code(c, a->pos, &ty_bool);
            k->a = to_bool(c, e, "! ");
            k->ev = ev_not;
            return fold(c, k);
        }
        if (t->k == T_DURATION && a->op == '-') {
            k = code(c, a->pos, &ty_duration);
            k->a = e; k->ev = ev_dur_neg; k->off = temp(c, &ty_duration);
            return k;
        }
        if (!type_is_num(t)) {
            if (a->op == '-') {
                Code *args[1] = { e };
                Code *r = call_named(c, a->pos, "operator-", args, 1, true);
                if (r) return r;
            }
            ERR(c, a->pos, "'%c' needs a number, this is a %s", a->op, type_str(t, b1, sizeof b1));
            return bad(c, a->pos);
        }
        if (a->op == '+') return e;
        if (a->op == '~') {
            if (type_is_float(t)) { ERR(c, a->pos, "~ works on whole numbers"); return bad(c, a->pos); }
            Type *rt = (t->k == T_BOOL || t->k == T_ENUM || t->k == T_NOTE) ? &ty_int : t;
            k = code(c, a->pos, rt);
            k->a = conv(c, e, rt, "", false);
            k->off2 = rt->k;
            k->ev = ev_bitnot;
            return fold(c, k);
        }
        Type *rt = type_is_float(t) ? &ty_float : (t->k == T_BOOL || t->k == T_ENUM || t->k == T_NOTE) ? &ty_int : t;
        k = code(c, a->pos, rt);
        k->a = conv(c, e, rt, "", false);
        k->off2 = rt->k;
        k->ev = type_is_float(rt) ? ev_neg_f : ev_neg_i;
        return fold(c, k);
    }
    case A_BINARY:
        return binop(c, a->pos, a->op, expr(c, a->a), expr(c, a->b));
    case A_LOGIC:
        k = code(c, a->pos, &ty_bool);
        k->a = to_bool(c, expr(c, a->a), a->op == P_AND ? "&&" : "||");
        k->b = to_bool(c, expr(c, a->b), a->op == P_AND ? "&&" : "||");
        k->ev = a->op == P_AND ? ev_and : ev_or;
        return fold(c, k);
    case A_COND: {
        Code *cond = to_bool(c, expr(c, a->a), "the condition of ?:");
        Code *x = rv(c, expr(c, a->b)), *y = rv(c, expr(c, a->c));
        Type *t;
        Type *tx = type_unconst(x->t), *ty = type_unconst(y->t);
        if (type_is_num(tx) && type_is_num(ty)) t = (tx->k == ty->k) ? tx : arith_type(x, y);
        else if (tx->k == T_DURATION && type_is_num(ty)) t = tx;
        else if (ty->k == T_DURATION && type_is_num(tx)) t = ty;
        else if (tx->k == T_NULLT) t = ty;
        else if (ty->k == T_NULLT) t = tx;
        else if (type_same(tx, ty)) t = tx;
        else { ERR(c, a->pos, "the two sides of ?: must be the same kind (%s / %s)", type_str(tx, b1, sizeof b1), ty->name); return bad(c, a->pos); }
        x = conv(c, x, t, "?:", false);
        y = conv(c, y, t, "?:", false);
        if (t->has_refs && (x->owned || y->owned)) { x = owned(c, x); y = owned(c, y); }
        k = code(c, a->pos, t);
        k->a = cond; k->b = x; k->c = y;
        k->owned = x->owned;
        if (t->k == T_PTR) k->pv = pv_cond; else k->ev = ev_cond;
        return fold(c, k);
    }
    case A_CALL:
        return call(c, a);
    case A_INDEX:
        return index_expr(c, a);
    case A_MEMBER: case A_ARROW:
        return member(c, a);
    case A_CAST: {
        Type *t = resolve(c, a->ts);
        Code *e = expr(c, a->a);
        if (t->k == T_VOID) {
            k = code(c, a->pos, &ty_void);
            Code *st = code(c, a->pos, &ty_void);
            st->a = e;
            k->a = e;
            k->ev = ev_comma;           /* evaluate, drop */
            k->b = const_int(c, a->pos, &ty_int, 0);
            k->t = &ty_void;
            return k;
        }
        e = rv(c, e);
        Type *from = type_unconst(e->t);
        if (from->k == T_PTR && t->k == T_PTR && !type_same(type_unconst(from->base), type_unconst(t->base))) {
            ERR(c, a->pos, "pointers can't be cast to other kinds of pointers in Cm7");
            return bad(c, a->pos);
        }
        if ((from->k == T_PTR) != (t->k == T_PTR) && from->k != T_NULLT) {
            ERR(c, a->pos, "pointers and numbers don't convert into each other in Cm7");
            return bad(c, a->pos);
        }
        return conv(c, e, t, "this cast", true);
    }
    case A_SIZEOF_T:
        return const_int(c, a->pos, &ty_int, resolve(c, a->ts)->size);
    case A_SIZEOF_E: {
        Code *e = expr(c, a->a);
        return const_int(c, a->pos, &ty_int, e->t ? e->t->size : 0);
    }
    case A_INIT:
        ERR(c, a->pos, "a { ... } list needs a type here: (chord){ ... }");
        return bad(c, a->pos);
    case A_COMPOUND: {
        Type *t = sized_from_init(c, resolve(c, a->ts), a->a);
        return build(c, t, a->a, -1);
    }
    case A_PREINC: case A_POSTINC:
        return incdec(c, a);
    case A_COMMA:
        k = code(c, a->pos, NULL);
        k->a = expr(c, a->a);
        k->b = rv(c, expr(c, a->b));
        k->t = k->b->t;
        k->owned = k->b->owned;
        if (k->t->k == T_PTR) { ERR(c, a->pos, "a pointer after ',' isn't supported"); }
        k->ev = ev_comma;
        return k;
    case A_ADDR:
        return addr_of(c, expr(c, a->a), a->pos);
    case A_DEREF: {
        Code *e = rv(c, expr(c, a->a));
        Type *t = type_unconst(e->t);
        if (t->k != T_PTR) { ERR(c, a->pos, "* follows a pointer, but this is a %s", type_str(t, b1, sizeof b1)); return bad(c, a->pos); }
        k = code(c, a->pos, t->base);
        k->a = e;
        k->ad = ad_deref;
        return place(k);
    }
    case A_ASSIGN:
        return assign(c, a);
    default:
        ERR(c, a->pos, "this isn't a value");
        return bad(c, a->pos);
    }
}

/* ------------------------------------------------------------------ */
/*  Statements                                                         */
/* ------------------------------------------------------------------ */

static Code *stmt(C *c, Ast *a);

static void push_scope(C *c, Scope *s) { s->up = c->scope; s->syms = NULL; c->scope = s; }
static void pop_scope(C *c) { c->scope = c->scope->up; }

static bool is_boxed_name(C *c, const char *name)
{
    for (int i = 0; i < c->nboxed; i++) if (!strcmp(c->boxed[i], name)) return true;
    return false;
}

/* names whose address is taken: &x, &x.f, &x[i] ... */
static void find_boxed(C *c, Ast *a)
{
    if (!a) return;
    if (a->k == A_ADDR) {
        Ast *r = a->a;
        while (r && (r->k == A_MEMBER || r->k == A_INDEX)) r = r->a;
        if (r && r->k == A_IDENT) {
            c->boxed = realloc(c->boxed, (size_t)(c->nboxed + 1) * sizeof *c->boxed);
            c->boxed[c->nboxed++] = r->name;
        }
    }
    find_boxed(c, a->a); find_boxed(c, a->b); find_boxed(c, a->c); find_boxed(c, a->d);
    find_boxed(c, a->body);
    for (int i = 0; i < a->n; i++) find_boxed(c, a->list[i]);
}

static void show_attach(C *c, Code *k, Code *lv, const char *name);
static void remember_global(Program *p, void *addr, Type *t);

static Code *declare(C *c, Ast *a)
{
    Type *t = resolve(c, a->ts);
    if (a->ts->is_const && !t->is_const && t->k != T_PTR) t = type_const(t);
    t = sized_from_init(c, t, a->a);
    if (t->k == T_ARRAY && t->len < 0) { ERR(c, a->pos, "%s needs a size or an initialiser", a->name); t = type_array(t->base, 1); }
    if (t->k == T_VOID) { ERR(c, a->pos, "a variable can't be void"); t = &ty_int; }
    if (t->k == T_STRUCT && t->opaque) ERR(c, a->pos, "%s is used before its fields are known", t->name);
    for (Sym *s = c->scope ? c->scope->syms : NULL; s; s = s->next)
        if (!strcmp(s->name, a->name)) { ERR(c, a->pos, "%s is already declared here", a->name); break; }

    if (a->is_static) {
        /* a static local is a global with a hidden name */
        Sym *s = sym_new(c, SYM_GLOBAL, a->name, a->pos);
        s->t = t;
        s->addr = calloc(1, (size_t)(t->size ? t->size : 1));
        remember_global(c->p, s->addr, t);
        s->is_const = t->is_const;
        Scope *saved = c->scope;
        Func *saved_fn = c->fn;
        int saved_frame = c->frame;
        Func *init = c->p->funcs[0];             /* the global initialiser */
        c->scope = NULL; c->fn = init; c->frame = init->frame;
        Code *gi = code(c, a->pos, type_unconst(t));
        gi->p = s->addr;
        gi->ex = ex_ginit;
        if (a->a) gi->a = a->a->k == A_INIT ? build(c, t, a->a, -1) : conv(c, expr(c, a->a), t, "this initialiser", false);
        init->frame = c->frame;
        c->scope = saved; c->fn = saved_fn; c->frame = saved_frame;
        Program *p = c->p;
        if (p->nginit == p->capginit) { p->capginit = p->capginit ? p->capginit * 2 : 64; p->ginit = realloc(p->ginit, (size_t)p->capginit * sizeof *p->ginit); }
        p->ginit[p->nginit++] = gi;
        s->next = c->scope->syms;
        c->scope->syms = s;
        Code *k = code(c, a->pos, &ty_void);
        k->ex = ex_nop;
        return k;
    }

    Sym *s = sym_new(c, SYM_LOCAL, a->name, a->pos);
    s->t = t;
    if (t->k == T_VOICE && a->a == NULL) ERR(c, a->pos, "a voice variable needs a value");

    if (a->is_keep) {
        if (t->has_refs) ERR(c, a->pos, "a keep variable can't hold parts, sounds, strings or pointers");
        int al = t->align < 1 ? 1 : t->align;
        c->keep_bytes = (c->keep_bytes + al - 1) / al * al;
        s->keep = true;
        s->off = c->keep_bytes;
        s->keep_slot = c->keep_slot;
        c->keep_bytes += t->size;
        Code *d = code(c, a->pos, type_unconst(t));
        d->off = s->off;
        d->a = a->a ? (a->a->k == A_INIT ? build(c, t, a->a, -1) : conv(c, expr(c, a->a), t, "this initialiser", false)) : NULL;
        if (!d->a) { d->a = conv(c, const_int(c, a->pos, &ty_int, 0), is_agg(t) ? &ty_int : t, "", false); if (is_agg(t)) d->a = build(c, t, &(Ast){ .k = A_INIT, .pos = a->pos }, -1); }
        c->nkeeps++;
        s->next = c->scope->syms;
        c->scope->syms = s;
        d->off2 = c->keep_slot;
        d->ex = ex_keep_decl;
        return d;
    }

    bool boxed = is_boxed_name(c, a->name);
    Code *k = code(c, a->pos, type_unconst(t));
    k->ex = ex_decl;
    if (boxed) {
        s->box_off = frame_alloc(c, 8, 8);
        add_ref_local(c, NULL, s->box_off);
        k->off = s->box_off;
        k->op = 1;
    } else {
        s->off = frame_alloc(c, t->size, t->align);
        if (t->has_refs) add_ref_local(c, type_unconst(t), s->off);
        k->off = s->off;
    }
    /* the variable exists in its own initialiser (C rules), but reading it there is a bug anyway */
    if (a->a) {
        if (a->a->k == A_INIT) k->a = build(c, t, a->a, boxed ? -1 : s->off);
        else if (t->k == T_ARRAY && type_unconst(t->base)->k == T_I8 && a->a->k == A_STRING) k->a = build(c, t, &(Ast){ .k = A_INIT, .pos = a->pos, .n = 1, .list = (Ast *[]){ a->a }, .ndesig = (int[]){ 0 }, .desig = (Desig *[]){ NULL } }, -1);
        else {
            Code *e = expr(c, a->a);
            e = pick_func_value(c, e, t);
            if (t->k == T_ARRAY) {
                if (!type_same(e->t, t)) ERR(c, a->pos, "an array is initialised with { ... }");
                k->a = e;
            } else k->a = conv(c, e, t, "this initialiser", false);
        }
    }
    if (!boxed && type_is_num(t) && !a->show_line) {
        Type *ut = type_unconst(t);
        k->ex = ut->k == T_FLOAT ? ex_decl_f : (ut->k == T_INT || ut->k == T_U64) ? ex_decl_i : ex_decl_scalar;
        k->t = ut;
    }
    s->next = c->scope->syms;
    c->scope->syms = s;
    if (a->show_line) {
        Code *lv = code(c, a->pos, type_unconst(t));
        if (boxed) { lv->ad = ad_box; lv->off = s->box_off; } else { lv->ad = ad_local; lv->off = s->off; }
        show_attach(c, k, lv, a->name);
    }
    return k;
}

static Code *block(C *c, Ast *a, bool new_scope)
{
    Scope sc;
    if (new_scope) push_scope(c, &sc);
    Code *k = code(c, a->pos, &ty_void);
    k->ex = ex_block;
    k->n = a->n;
    k->list = arena_alloc(c->p, (size_t)(a->n ? a->n : 1) * sizeof *k->list);
    for (int i = 0; i < a->n; i++) k->list[i] = stmt(c, a->list[i]);
    if (new_scope) pop_scope(c);
    return k;
}

/* the root variable an assignment line changes: x = ..., x.f += ..., x[i]++ */
static Ast *assigned_root(Ast *e)
{
    if (!e) return NULL;
    if (e->k == A_ASSIGN || e->k == A_PREINC || e->k == A_POSTINC) {
        Ast *r = e->a;
        while (r && (r->k == A_MEMBER || r->k == A_INDEX)) r = r->a;
        return r && r->k == A_IDENT ? r : NULL;
    }
    if (e->k == A_CALL) {
        /* part_note(&p, ...): show what was pointed at */
        for (int i = 0; i < e->n; i++)
            if (e->list[i]->k == A_ADDR && e->list[i]->a->k == A_IDENT) return e->list[i]->a;
    }
    return NULL;
}

static Code *stmt(C *c, Ast *a)
{
    Code *k;
    switch (a->k) {
    case S_BLOCK:
        return block(c, a, a->op != 1);
    case S_EMPTY:
    case D_STRUCT: case D_ENUM:
        if (a->sdef) define_struct(c, a->sdef);
        if (a->edef) define_enum(c, a->edef);
        k = code(c, a->pos, &ty_void);
        k->ex = ex_nop;
        return k;
    case S_DECL:
        return declare(c, a);
    case S_EXPR:
        k = code(c, a->pos, &ty_void);
        k->a = expr(c, a->a);
        if (k->a->t && k->a->t->k == T_PTR && !k->a->pv) k->a->pv = pv_null;
        if (!k->a->ev && k->a->t->k != T_PTR) k->a->ev = ev_const;
        k->ex = ex_expr;
        if (!a->show_line && k->a->ev && (!k->a->t || (!k->a->t->has_refs && k->a->t->k != T_PTR)))
            k->ex = ex_expr_plain;
        if (a->show_line) {
            Ast *root = assigned_root(a->a);
            if (root) {
                Code *lv = expr(c, root);
                if (lv->lvalue && lv->ad) show_attach(c, k, lv, root->name);
            }
        }
        return k;
    case S_IF:
        k = code(c, a->pos, &ty_void);
        k->a = to_bool(c, expr(c, a->a), "the if condition");
        k->b = stmt(c, a->b);
        if (a->c) k->c = stmt(c, a->c);
        k->ex = ex_if;
        return k;
    case S_WHILE: case S_DO:
        k = code(c, a->pos, &ty_void);
        k->a = to_bool(c, expr(c, a->a), "the loop condition");
        c->loops++;
        k->b = stmt(c, a->b);
        c->loops--;
        k->ex = a->k == S_WHILE ? ex_while : ex_do;
        return k;
    case S_FOR: {
        Scope sc;
        push_scope(c, &sc);
        k = code(c, a->pos, &ty_void);
        if (a->a) k->a = stmt(c, a->a);
        if (a->b) k->b = to_bool(c, expr(c, a->b), "the for condition");
        if (a->c) k->c = expr(c, a->c);
        c->loops++;
        k->d = stmt(c, a->d);
        c->loops--;
        pop_scope(c);
        k->ex = ex_for;
        return k;
    }
    case S_REPEAT:
        k = code(c, a->pos, &ty_void);
        k->a = conv(c, expr(c, a->a), &ty_int, "repeat's count", false);
        c->loops++;
        k->b = stmt(c, a->b);
        c->loops--;
        k->ex = ex_repeat;
        return k;
    case S_BREAK:
        if (!c->loops && !c->switches) ERR(c, a->pos, "break outside a loop or switch");
        k = code(c, a->pos, &ty_void);
        k->ex = ex_break;
        return k;
    case S_CONTINUE:
        if (!c->loops) ERR(c, a->pos, "continue outside a loop");
        k = code(c, a->pos, &ty_void);
        k->ex = ex_continue;
        return k;
    case S_RETURN: {
        Type *rt = c->fn->sig->ret;
        k = code(c, a->pos, &ty_void);
        k->ex = ex_return;
        if (a->a) {
            if (rt->k == T_VOID) {
                Code *e = expr(c, a->a);
                if (e->t && e->t->k != T_VOID) ERR(c, a->pos, "%s() returns nothing (void), but this returns a value", c->fn->name);
                Code *s = code(c, a->pos, &ty_void);
                s->a = e; s->ex = ex_expr;
                Code *blk = code(c, a->pos, &ty_void);
                blk->ex = ex_block;
                blk->n = 2;
                blk->list = arena_alloc(c->p, 2 * sizeof *blk->list);
                blk->list[0] = s;
                blk->list[1] = k;
                return blk;
            }
            Code *e = expr(c, a->a);
            e = pick_func_value(c, e, rt);
            char what[96];
            snprintf(what, sizeof what, "%s()'s result", c->fn->name);
            k->a = a->a->k == A_INIT ? build(c, rt, a->a, -1) : conv(c, e, rt, what, false);
            if (type_is_num(rt)) k->ex = ex_return_scalar;
        } else if (rt->k != T_VOID) {
            ERR(c, a->pos, "%s() must return a value here", c->fn->name);
        }
        if (a->show_line && a->a && a->a->k == A_IDENT) {
            /* return p; //show  -> show p, then return it */
            Code *lv = expr(c, a->a);
            if (lv->lvalue && lv->ad) {
                Code *sh = code(c, a->pos, &ty_void);
                sh->a = const_int(c, a->pos, &ty_int, 0);
                sh->ex = ex_expr;
                show_attach(c, sh, lv, a->a->name);
                Code *blk = code(c, a->pos, &ty_void);
                blk->ex = ex_block;
                blk->n = 2;
                blk->list = arena_alloc(c->p, 2 * sizeof *blk->list);
                blk->list[0] = sh;
                blk->list[1] = k;
                return blk;
            }
        }
        return k;
    }
    case S_SWITCH: {
        k = code(c, a->pos, &ty_void);
        k->a = conv(c, expr(c, a->a), &ty_int, "switch's value", false);
        Ast *body = a->b;
        if (body->k != S_BLOCK) { ERR(c, a->pos, "switch needs a { ... } block"); k->ex = ex_nop; return k; }
        Scope sc;
        push_scope(c, &sc);
        c->switches++;
        int64_t *vals = arena_alloc(c->p, (size_t)(body->n + 1) * sizeof *vals);
        int *at = arena_alloc(c->p, (size_t)(body->n + 1) * sizeof *at);
        int ncase = 0, def = -1;
        Code **items = arena_alloc(c->p, (size_t)(body->n ? body->n : 1) * sizeof *items);
        int nitems = 0;
        for (int i = 0; i < body->n; i++) {
            Ast *s = body->list[i];
            if (s->k == S_CASE) {
                int64_t v = const_expr(c, s->a, "a case value");
                for (int j = 0; j < ncase; j++) if (vals[j] == v) ERR(c, s->pos, "case %lld appears twice", (long long)v);
                vals[ncase] = v;
                at[ncase++] = nitems;
                continue;
            }
            if (s->k == S_DEFAULT) { def = nitems; continue; }
            items[nitems++] = stmt(c, s);
        }
        c->switches--;
        pop_scope(c);
        k->list = items;
        k->n = nitems;
        k->p = vals;
        k->p2 = at;
        k->off = ncase;
        k->off2 = def;
        k->ex = ex_switch;
        return k;
    }
    case S_CASE: case S_DEFAULT:
        ERR(c, a->pos, "case/default belong directly inside a switch's { }");
        k = code(c, a->pos, &ty_void);
        k->ex = ex_nop;
        return k;
    default:
        ERR(c, a->pos, "this isn't a statement");
        k = code(c, a->pos, &ty_void);
        k->ex = ex_nop;
        return k;
    }
}

/* ------------------------------------------------------------------ */
/*  //show                                                             */
/* ------------------------------------------------------------------ */

static void show_attach(C *c, Code *k, Code *lv, const char *name)
{
    k->c = lv;
    k->p = (void *)arena_strdup(c->p, name, -1);
    k->p2 = (void *)ex_show_hook;
}

/* ------------------------------------------------------------------ */
/*  Functions                                                          */
/* ------------------------------------------------------------------ */

static void compile_func(C *c, Func *f)
{
    if (f->compiled || f->native || !f->ast || !f->ast->body) return;
    f->compiled = true;
    C saved = *c;
    c->fn = f;
    c->frame = 0;
    c->scope = NULL;
    c->nboxed = 0;
    c->boxed = NULL;
    c->loops = c->switches = 0;
    c->keeps = NULL; c->nkeeps = c->capkeeps = 0; c->keep_bytes = 0;
    find_boxed(c, f->ast->body);
    Scope sc;
    push_scope(c, &sc);
    f->poff = calloc((size_t)(f->sig->n ? f->sig->n : 1), sizeof *f->poff);
    Code *prologue[64];
    int nprologue = 0;
    for (int i = 0; i < f->sig->n; i++) {
        Type *t = f->sig->params[i];
        f->poff[i] = frame_alloc(c, t->size, t->align);
        if (!f->pnames[i]) continue;
        Sym *s = sym_new(c, SYM_LOCAL, f->pnames[i], f->ast->params[i].pos);
        s->t = t;
        s->off = f->poff[i];
        if (is_boxed_name(c, f->pnames[i]) && nprologue < 64) {
            s->box_off = frame_alloc(c, 8, 8);
            add_ref_local(c, NULL, s->box_off);
            Code *bp = code(c, s->pos, t);
            bp->off = s->off;
            bp->off2 = s->box_off;
            bp->ex = ex_box_param;
            prologue[nprologue++] = bp;
        } else if (t->has_refs) add_ref_local(c, type_unconst(t), s->off);
        s->next = c->scope->syms;
        c->scope->syms = s;
    }
    c->keep_slot = frame_alloc(c, 16, 8);     /* base pointer + first-sample flag */
    Code *body = block(c, f->ast->body, false);
    pop_scope(c);
    if (nprologue || c->nkeeps) {
        Code *k = code(c, f->pos, &ty_void);
        k->ex = ex_block;
        k->n = nprologue + 1 + (c->nkeeps ? 1 : 0);
        k->list = arena_alloc(c->p, (size_t)k->n * sizeof *k->list);
        int j = 0;
        for (int i = 0; i < nprologue; i++) k->list[j++] = prologue[i];
        if (c->nkeeps) {
            Code *ke = code(c, f->pos, &ty_void);
            ke->ex = ex_keep_enter;
            ke->off = c->keep_bytes;
            ke->off2 = c->keep_slot;
            k->list[j++] = ke;
        }
        k->list[j++] = body;
        body = k;
    }
    f->body = body;
    f->frame = (c->frame + 15) & ~15;
    /* simple: numbers in and out, nothing to clean up, no boxes or keeps */
    f->pkind = calloc((size_t)(f->sig->n ? f->sig->n : 1), 1);
    bool simple = f->n_ref == 0 && !nprologue
               && (type_is_num(f->sig->ret) || f->sig->ret->k == T_VOID);
    for (int i = 0; i < f->sig->n; i++) {
        Type *pt = type_unconst(f->sig->params[i]);
        bool plain_agg = (pt->k == T_STRUCT || pt->k == T_DURATION) && !pt->has_refs && !pt->has_fns;
        bool ptrlike = pt->k == T_VOICE || pt->k == T_HANDLE;
        if (!type_is_num(pt) && !plain_agg && !ptrlike) simple = false;
        f->pkind[i] = (pt->k == T_INT || pt->k == T_U64 || ptrlike) ? 0 : pt->k == T_FLOAT ? 1 : plain_agg ? 3 : 2;
    }
    f->simple = simple;
    {   /* the same, giving back a plain struct */
        Type *rt = type_unconst(f->sig->ret);
        bool ok = !nprologue && (rt->k == T_STRUCT || rt->k == T_DURATION) && !rt->has_refs && !rt->has_fns;
        for (int i = 0; i < f->sig->n; i++) if (f->pkind[i] == 2) ok = false;
        f->agg_simple = ok && f->n_ref == 0;
        f->agg_simple_refs = ok;
        bool s2 = !nprologue && (type_is_num(f->sig->ret) || f->sig->ret->k == T_VOID);
        for (int i = 0; i < f->sig->n; i++) if (f->pkind[i] == 2) s2 = false;
        f->simple_refs = s2;
    }
    free(c->boxed);
    free(c->keeps);
    Diags *d = c->d;
    *c = saved;
    c->d = d;
}

static Func *new_func(C *c, const char *name, Pos pos)
{
    Func *f = arena_alloc(c->p, sizeof *f);
    f->name = name;
    f->pos = pos;
    f->prog = c->p;
    Program *p = c->p;
    if (p->nfuncs == p->capfuncs) { p->capfuncs = p->capfuncs ? p->capfuncs * 2 : 256; p->funcs = realloc(p->funcs, (size_t)p->capfuncs * sizeof *p->funcs); }
    p->funcs[p->nfuncs++] = f;
    return f;
}

static void declare_func(C *c, Ast *a)
{
    Type *ret = resolve(c, a->ts);
    int n = a->nparams;
    Type **ps = arena_alloc(c->p, (size_t)(n ? n : 1) * sizeof *ps);
    const char **names = arena_alloc(c->p, (size_t)(n ? n : 1) * sizeof *names);
    Ast **defs = arena_alloc(c->p, (size_t)(n ? n : 1) * sizeof *defs);
    for (int i = 0; i < n; i++) {
        Type *t = resolve(c, a->params[i].ts);
        if (t->k == T_ARRAY) t = type_ptr(t->base);     /* int a[] parameter = pointer */
        if (t->k == T_VOID) { ERR(c, a->params[i].pos, "a parameter can't be void"); t = &ty_int; }
        ps[i] = t;
        names[i] = a->params[i].name;
        defs[i] = a->params[i].def;
        if (i > 0 && defs[i - 1] && !defs[i]) ERR(c, a->params[i].pos, "after a parameter with a default, all must have defaults");
    }
    if (ret->k == T_ARRAY) { ERR(c, a->pos, "a function can't return an array (wrap it in a struct)"); ret = &ty_int; }
    FuncSig *sig = arena_alloc(c->p, sizeof *sig);
    sig->ret = ret;
    sig->params = ps;
    sig->n = n;
    sig->variadic = a->variadic;

    Sym *s = map_get(c->g, a->name);
    if (s && s->k != SYM_FUNC) { ERR(c, a->pos, "%s is already defined as something else", a->name); return; }
    if (s) {
        for (Func *g = s->f; g; g = g->next_overload) {
            bool same = g->sig->n == n;
            for (int i = 0; same && i < n; i++) if (!type_same(g->sig->params[i], ps[i])) same = false;
            if (!same) continue;
            if (g->ast && g->ast->body && a->body) { ERR(c, a->pos, "%s() is already defined (line %d)", a->name, g->pos.line); return; }
            if (a->body) { g->ast = a; g->pnames = names; g->pdefaults = defs; g->pos = a->pos; }
            return;                                     /* a prototype of an existing one */
        }
    }
    Func *f = new_func(c, a->name, a->pos);
    f->sig = sig;
    f->pnames = names;
    f->pdefaults = defs;
    f->ast = a;
    f->is_voice = n == 1 && ps[0]->k == T_VOICE;
    if (a->is_extern) {
        if (!native_bind(c->p, f, a->cname ? a->cname : a->name, c->d)) { /* reported */ }
    } else if (!a->body && !c->in_prelude) {
        /* a prototype: the body comes later */
    }
    if (s) {
        Func *last = s->f;
        while (last->next_overload) last = last->next_overload;
        last->next_overload = f;
    } else {
        s = sym_new(c, SYM_FUNC, a->name, a->pos);
        s->f = f;
        map_put(c->g, s);
    }
}

static void remember_global(Program *p, void *addr, Type *t)
{
    if (p->nglob == p->capglob) {
        p->capglob = p->capglob ? p->capglob * 2 : 64;
        p->gaddr = realloc(p->gaddr, (size_t)p->capglob * sizeof *p->gaddr);
        p->gtype = realloc(p->gtype, (size_t)p->capglob * sizeof *p->gtype);
    }
    p->gaddr[p->nglob] = addr;
    p->gtype[p->nglob++] = t;
}

static void declare_global(C *c, Ast *a)
{
    Type *t = resolve(c, a->ts);
    if (a->ts->is_const && !t->is_const && t->k != T_PTR) t = type_const(t);
    t = sized_from_init(c, t, a->a);
    if (t->k == T_ARRAY && t->len < 0) { ERR(c, a->pos, "%s needs a size or an initialiser", a->name); t = type_array(t->base, 1); }
    if (t->k == T_VOICE || t->k == T_HANDLE) ERR(c, a->pos, "a %s can't be kept in a global (it only exists while a note plays)", t->name);
    if (a->is_keep) ERR(c, a->pos, "keep is for variables inside voice functions");
    if (map_get(c->g, a->name)) { ERR(c, a->pos, "%s is already defined", a->name); return; }
    Sym *s = sym_new(c, SYM_GLOBAL, a->name, a->pos);
    s->t = t;
    s->is_const = t->is_const;
    s->addr = calloc(1, (size_t)(t->size ? t->size : 1));
    remember_global(c->p, s->addr, t);
    map_put(c->g, s);
}

static void init_global(C *c, Ast *a)
{
    Sym *s = map_get(c->g, a->name);
    if (!s || s->k != SYM_GLOBAL || !a->a) return;
    Func *init = c->p->funcs[0];
    c->fn = init;
    c->frame = init->frame;
    Code *gi = code(c, a->pos, type_unconst(s->t));
    gi->p = s->addr;
    gi->ex = ex_ginit;
    if (a->a->k == A_INIT) gi->a = build(c, s->t, a->a, -1);
    else if (s->t->k == T_ARRAY && a->a->k == A_STRING) gi->a = build(c, s->t, &(Ast){ .k = A_INIT, .pos = a->pos, .n = 1, .list = (Ast *[]){ a->a }, .ndesig = (int[]){ 0 }, .desig = (Desig *[]){ NULL } }, -1);
    else gi->a = conv(c, pick_func_value(c, expr(c, a->a), s->t), s->t, "this initialiser", false);
    init->frame = c->frame;
    c->fn = NULL;
    Program *p = c->p;
    if (p->nginit == p->capginit) { p->capginit = p->capginit ? p->capginit * 2 : 64; p->ginit = realloc(p->ginit, (size_t)p->capginit * sizeof *p->ginit); }
    p->ginit[p->nginit++] = gi;
}

static void define_const(C *c, Ast *a)
{
    if (map_get(c->g, a->name)) { ERR(c, a->pos, "%s is already defined", a->name); return; }
    Func *init = c->p->funcs[0];
    c->fn = init;
    c->frame = init->frame;
    Code *k = rv(c, expr(c, a->a));
    init->frame = c->frame;
    c->fn = NULL;
    Sym *s = sym_new(c, SYM_CONST, a->name, a->pos);
    s->t = k->t;
    if (k->is_const && type_is_scalar(k->t)) s->v = k->k;
    else s->code = k;
    map_put(c->g, s);
}

static void typedef_(C *c, Ast *a)
{
    Type *t = resolve(c, a->ts);
    if (!a->name) return;
    Sym *old = map_get(c->g, a->name);
    if (old) {
        if (old->k == SYM_TYPE && (old->t == t || (old->t->opaque && t->k == T_STRUCT))) { old->t = t; return; }
        if (old->k == SYM_TYPE && old->t->opaque && old->t->k == T_STRUCT) { old->t = t; return; }
        ERR(c, a->pos, "%s is already defined", a->name);
        return;
    }
    Sym *s = sym_new(c, SYM_TYPE, a->name, a->pos);
    s->t = t;
    map_put(c->g, s);
}

/* ------------------------------------------------------------------ */
/*  Building a program                                                 */
/* ------------------------------------------------------------------ */

extern const char cm7_prelude_text[];
/* the standard libraries (the files in lib/std), built in like the prelude */
typedef struct { const char *name, *text; } StdLib;
extern const StdLib cm7_std_libs[];
bool parse(Program *prog, Tokens *t, AstList *out, Diags *d);
void parse_reset_types(void);

typedef struct { AstList items; Tokens toks; const char *file; bool prelude; } Unit;

static char *read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = 0;
    fclose(f);
    return buf;
}

static void add_unit(Program *p, Unit **units, int *n, const char *text, const char *file, bool prelude, int depth)
{
    if (depth > 16) { diag(&p->diags, (Pos){ file, 1, 1 }, "imports go too deep (an import loop?)"); return; }
    for (int i = 0; i < *n; i++) if (!strcmp((*units)[i].file, file)) return;   /* once */
    *units = realloc(*units, (size_t)(*n + 1) * sizeof **units);
    Unit *u = &(*units)[*n];
    memset(u, 0, sizeof *u);
    u->file = arena_strdup(p, file, -1);
    u->prelude = prelude;
    (*n)++;
    int idx = *n - 1;
    lex(text, (*units)[idx].file, &(*units)[idx].toks, &p->diags);
    /* includes and imports first: the types they declare must be known
     * while this file is parsed (the parser tells types from names) */
    Tokens *tk = &(*units)[idx].toks;
    int depth_b = 0;
    /* add_unit below moves *units (realloc): tk is found again each time,
     * the loop's test included (it read freed memory, and an #include
     * after one that includes others was sometimes never seen) */
    for (int i = 0; tk = &(*units)[idx].toks, i < tk->n; i++) {
        Token *t = &tk->v[i];
        if (t->k == TK_PUNCT && (t->id == '{' || t->id == '(')) { depth_b++; continue; }
        if (t->k == TK_PUNCT && (t->id == '}' || t->id == ')')) { depth_b--; continue; }
        if (depth_b) continue;
        char name[160];
        bool std = false;
        Pos at = t->pos;
        name[0] = 0;
        if (t->k == TK_PUNCT && t->id == '#' && i + 2 < tk->n && tk->v[i + 1].k == TK_IDENT
            && tk->v[i + 1].len == 7 && !strncmp(tk->v[i + 1].s, "include", 7) && tk->v[i + 2].pos.line == t->pos.line) {
            Token *w = &tk->v[i + 2];
            at = w->pos;
            if (w->k == TK_STRING) snprintf(name, sizeof name, "%s", w->str);
            else if (w->k == TK_PUNCT && w->id == '<') {
                int n2 = 0;
                for (int j = i + 3; j < tk->n && tk->v[j].pos.line == t->pos.line && !(tk->v[j].k == TK_PUNCT && tk->v[j].id == '>'); j++)
                    if (n2 + tk->v[j].len < (int)sizeof name - 1) { memcpy(name + n2, tk->v[j].s, (size_t)tk->v[j].len); n2 += tk->v[j].len; }
                name[n2] = 0;
                if (n2 > 4 && !strcmp(name + n2 - 4, ".cm7")) name[n2 - 4] = 0;
                if (!strcmp(name, "cm7.h") || !strcmp(name, "cm7")) name[0] = 0;   /* the prelude */
                std = true;
            }
        } else if (t->k == TK_KEYWORD && t->id == KW_IMPORT && i + 1 < tk->n && tk->v[i + 1].k == TK_STRING) {
            at = tk->v[i + 1].pos;
            snprintf(name, sizeof name, "%s", tk->v[i + 1].str);
        }
        if (!name[0]) continue;
        if (std) {                                /* #include <name> */
            const StdLib *lib = NULL;
            for (int k = 0; cm7_std_libs[k].name; k++) if (!strcmp(cm7_std_libs[k].name, name)) lib = &cm7_std_libs[k];
            if (!lib) {
                char known[512] = "";
                for (int k = 0; cm7_std_libs[k].name; k++)
                    snprintf(known + strlen(known), sizeof known - strlen(known), "%s<%s>", k ? ", " : "", cm7_std_libs[k].name);
                diag(&p->diags, at, "there is no standard library <%s> (there are: %s)", name, known);
                continue;
            }
            char lf[160];
            snprintf(lf, sizeof lf, "<%s>", lib->name);
            add_unit(p, units, n, lib->text, lf, false, depth + 1);
            continue;
        }
        char path[4096];
        const char *slash = strrchr(file, '/');
        if (name[0] == '/' || !slash) snprintf(path, sizeof path, "%s", name);
        else snprintf(path, sizeof path, "%.*s/%s", (int)(slash - file), file, name);
        char *txt = read_file(path);
        if (!txt) { diag(&p->diags, at, "can't read %s", path); continue; }
        add_unit(p, units, n, txt, path, false, depth + 1);
        free(txt);
    }
    parse(p, &(*units)[idx].toks, &(*units)[idx].items, &p->diags);
}

Program *program_build(const char *text, const char *file)
{
    Program *p = calloc(1, sizeof *p);
    static _Atomic uint64_t next_serial = 1;
    if (p) p->serial = next_serial++;
    if (!p) abort();
    building = p;
    p->file = strdup(file ? file : "song.cm7");
    parse_reset_types();
    jmp_buf bail;
    p->diags.bail = &bail;
    Unit *units = NULL;
    int nunits = 0;
    C c = { 0 };
    c.p = p;
    c.d = &p->diags;
    c.g = calloc(1, sizeof *c.g);
    p->scope = c.g;
    if (setjmp(bail)) {
        diag(&p->diags, (Pos){ p->file, 0, 0 }, "too many errors, stopping");
        goto done;
    }
    /* the global initialiser is function 0 */
    Func *init = new_func(&c, "<globals>", (Pos){ p->file, 1, 1 });
    init->sig = arena_alloc(p, sizeof *init->sig);
    init->sig->ret = &ty_void;
    init->sig->params = arena_alloc(p, sizeof(Type *));

    add_unit(p, &units, &nunits, cm7_prelude_text, "prelude.cm7", true, 0);
    add_unit(p, &units, &nunits, text, p->file, false, 0);
    if (p->diags.count) goto done;

    /* pass 1: types and constants, in order */
    for (int u = 0; u < nunits; u++) {
        c.in_prelude = units[u].prelude;
        for (int i = 0; i < units[u].items.n; i++) {
            Ast *a = units[u].items.v[i];
            if (a->k == D_TYPEDEF) typedef_(&c, a);
            else if (a->k == D_STRUCT && a->sdef) define_struct(&c, a->sdef);
            else if (a->k == D_ENUM && a->edef) define_enum(&c, a->edef);
            else if (a->k == D_DEFINE) define_const(&c, a);
            else if ((a->k == D_VAR || a->k == D_FUNC) && (a->ts && (a->ts->sdef || a->ts->edef))) {
                /* struct defined with a variable: struct x { } v; */
                if (a->ts->sdef) { a->ts->sdef = NULL; }
            }
        }
    }
    /* pass 2: functions and globals */
    for (int u = 0; u < nunits; u++) {
        c.in_prelude = units[u].prelude;
        for (int i = 0; i < units[u].items.n; i++) {
            Ast *a = units[u].items.v[i];
            if (a->k == D_FUNC) declare_func(&c, a);
            else if (a->k == D_VAR) declare_global(&c, a);
        }
    }
    /* pass 3: code */
    for (int u = 0; u < nunits; u++) {
        c.in_prelude = units[u].prelude;
        for (int i = 0; i < units[u].items.n; i++) {
            Ast *a = units[u].items.v[i];
            if (a->k == D_VAR) init_global(&c, a);
        }
    }
    for (int i = 1; i < p->nfuncs; i++) compile_func(&c, p->funcs[i]);
    if (p->diags.count == 0)
        for (int i = 1; i < p->nfuncs; i++) jit_func(p, p->funcs[i]);   /* machine code where it can */
    for (int i = 1; i < p->nfuncs; i++) {
        Func *f = p->funcs[i];
        if (!f->native && !f->body && f->ast && !f->ast->body)
            diag(&p->diags, f->pos, "%s() is declared but never written", f->name);
    }
    /* the initialiser's body: all global initialisers in order */
    init->body = arena_alloc(p, sizeof(Code));
    init->body->ex = ex_block;
    init->body->n = p->nginit;
    init->body->list = p->ginit;
    init->frame = (init->frame + 15) & ~15;
done:
    p->diags.bail = NULL;
    for (int u = 0; u < nunits; u++) { free(units[u].items.v); tokens_free(&units[u].toks); }
    free(units);
    p->ok = p->diags.count == 0;
    building = NULL;
    return p;
}

/* A function called by name (the API, the editor's play buttons): of its
 * overloads, the Cm7 one that needs the fewest arguments. Never a native
 * one: a song's turn() must not find the prelude's turn(note, ...). */
Func *program_find(Program *p, const char *name)
{
    Sym *s = map_get(p->scope, name);
    if (!s || s->k != SYM_FUNC) return NULL;
    Func *best = NULL;
    for (Func *f = s->f; f; f = f->next_overload)
        if (!f->native && (!best || required_params(f) < required_params(best))) best = f;
    return best;
}

Type *program_type(Program *p, const char *name)
{
    Sym *s = map_get(p->scope, name);
    return s && s->k == SYM_TYPE ? s->t : NULL;
}

void program_free(Program *p)
{
    if (!p) return;
    native_free_closures(p);
    for (int i = 0; i < p->nglob; i++) { val_release(p->gtype[i], p->gaddr[i]); free(p->gaddr[i]); }
    free(p->gaddr);
    free(p->gtype);
    free(p->scope);
    for (int i = 0; i < p->nfuncs; i++) {
        Func *f = p->funcs[i];
        free(f->ref_locals);
        free(f->ref_offs);
        free(f->poff);
        free(f->pkind);
        free(f->vg_idx);
        jit_free(f);
        if (f->native) { free(f->native->cif); free(f->native->atypes); free(f->native); }
    }
    for (Type *t = p->types, *n; t; t = n) {
        n = t->next_owned;
        if (!t->fields_shared) {
            free(t->fields);
            if (t->sig) { free(t->sig->params); free(t->sig); }
        }
        if (t->ffi) { free(((ffi_type_like *)t->ffi)->elements); free(t->ffi); }
        free(t);
    }
    for (int i = 0; i < p->nstatics; i++) free(p->statics[i]);
    free(p->statics);
    free(p->funcs);
    free(p->ginit);
    free(p->diags.text);
    free(p->file);
    arena_free(p);
    free(p);
}
