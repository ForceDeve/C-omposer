/*
 * native.c — Cm7 calling the C engine, and the engine calling Cm7 back.
 *
 * The library is declared in prelude.cm7 as `extern` functions with C's
 * types (int32_t, float32 ...). Calls go through libffi, so a new engine
 * function needs only its declaration there. The rules that keep Cm7 safe:
 *   - a part/sound passed by value is consumed by the engine: it gets the
 *     object's buffers if nobody else holds them, a copy otherwise
 *   - `part *` / `sound *`: the object is unshared first, then changed
 *   - a Cm7 function handed to C (a voice in an instrument) becomes a real
 *     C function pointer: a libffi closure that runs the interpreter
 * Symbols are found with dlsym, so the program embedding the interpreter is
 * linked with -rdynamic and the whole runtime.
 */
#define _GNU_SOURCE
#include "run.h"
#include "music.h"
#include "voice.h"

#include <dlfcn.h>
#include <ffi.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  ffi types                                                          */
/* ------------------------------------------------------------------ */

static ffi_type *part_elems[] = { &ffi_type_pointer, &ffi_type_uint32, &ffi_type_uint32, &ffi_type_uint32, NULL };
static ffi_type ffi_part = { 0, 0, FFI_TYPE_STRUCT, part_elems };
static ffi_type *sound_elems[] = { &ffi_type_pointer, &ffi_type_pointer, &ffi_type_uint32, &ffi_type_uint32, &ffi_type_pointer, NULL };
static ffi_type ffi_sound = { 0, 0, FFI_TYPE_STRUCT, sound_elems };

static int count_elems(Type *t)
{
    if (t->k == T_ARRAY) return t->len * count_elems(t->base);
    if (t->k == T_STRUCT) { int n = 0; for (int i = 0; i < t->nfields; i++) n += count_elems(t->fields[i].t); return n; }
    return 1;
}

static ffi_type *ffi_of(Type *t);

static void fill_elems(Type *t, ffi_type **out, int *n)
{
    if (t->k == T_ARRAY) { for (int i = 0; i < t->len; i++) fill_elems(t->base, out, n); return; }
    if (t->k == T_STRUCT) { for (int i = 0; i < t->nfields; i++) fill_elems(t->fields[i].t, out, n); return; }
    out[(*n)++] = ffi_of(t);
}

static ffi_type *ffi_of(Type *t)
{
    t = type_unconst(t);
    switch (t->k) {
    case T_VOID: return &ffi_type_void;
    case T_BOOL: case T_U8: case T_NOTE: return &ffi_type_uint8;
    case T_I8: return &ffi_type_sint8;
    case T_I16: return &ffi_type_sint16;
    case T_U16: return &ffi_type_uint16;
    case T_I32: case T_ENUM: return &ffi_type_sint32;
    case T_U32: return &ffi_type_uint32;
    case T_INT: return &ffi_type_sint64;
    case T_U64: return &ffi_type_uint64;
    case T_FLOAT: return &ffi_type_double;
    case T_F32: return &ffi_type_float;
    case T_PART: return &ffi_part;
    case T_SOUND: return &ffi_sound;
    case T_STRUCT: {
        if (t->ffi) return t->ffi;
        int n = count_elems(t);
        ffi_type *ft = calloc(1, sizeof *ft);
        ffi_type **el = calloc((size_t)n + 1, sizeof *el);
        int k = 0;
        fill_elems(t, el, &k);
        ft->type = FFI_TYPE_STRUCT;
        ft->elements = el;
        t->ffi = ft;
        return ft;
    }
    default: return &ffi_type_pointer;   /* strings, pointers, functions, voices, handles */
    }
}

/* ------------------------------------------------------------------ */
/*  The fast path                                                      */
/* ------------------------------------------------------------------ */

/* On x86-64 (System V) and ARM64, integer-like and float-like arguments go
 * in two separate register files, in order. So any function with at most
 * 6 integer and 8 float scalar arguments can be called through one fixed
 * signature: unused registers are ignored. A float32 travels in the low
 * half of a float register; an 8-byte struct of two floats (stereo) packed
 * in one; an 8-byte struct of one pointer (delay_line) in an int register. */
#if (defined(__x86_64__) && !defined(_WIN32)) || defined(__aarch64__)
#define HAVE_FAST 1
#endif

enum { FA_INT, FA_F64, FA_F32, FA_PAIR, FA_STR, FA_FUNC, FA_PTR };
enum { FR_VOID, FR_INT, FR_U8, FR_I32, FR_U32, FR_F64, FR_F32, FR_PAIR, FR_PTR };

static bool is_float_pair(Type *t)
{
    t = type_unconst(t);
    return t->k == T_STRUCT && t->size == 8 && t->nfields == 2
        && type_unconst(t->fields[0].t)->k == T_F32 && type_unconst(t->fields[1].t)->k == T_F32;
}

static void classify_fast(Func *f)
{
#ifdef HAVE_FAST
    Native *nt = f->native;
    FuncSig *s = f->sig;
    int ni = 0, nf = 0;
    if (s->n > 14) return;
    for (int i = 0; i < s->n; i++) {
        Type *t = type_unconst(s->params[i]);
        uint8_t cl;
        switch (t->k) {
        case T_FLOAT: cl = FA_F64; break;
        case T_F32: cl = FA_F32; break;
        case T_STRING: cl = FA_STR; break;
        case T_FUNC: cl = FA_FUNC; break;
        case T_VOICE: case T_HANDLE: cl = FA_PTR; break;
        case T_PTR: {
            Type *b = type_unconst(t->base);
            if (b->k == T_PART || b->k == T_SOUND) return;   /* needs unsharing: slow path */
            cl = FA_PTR;
            break;
        }
        case T_STRUCT:
            if (is_float_pair(t)) { cl = FA_PAIR; break; }
            return;
        default:
            if (type_is_int(t)) { cl = FA_INT; break; }
            return;
        }
        bool fl = cl == FA_F64 || cl == FA_F32 || cl == FA_PAIR;
        if (fl) { if (nf == 8) return; nt->aslot[i] = (uint8_t)nf++; }
        else { if (ni == 6) return; nt->aslot[i] = (uint8_t)ni++; }
        nt->aclass[i] = cl;
    }
    Type *r = type_unconst(s->ret);
    switch (r->k) {
    case T_VOID: nt->rclass = FR_VOID; break;
    case T_FLOAT: nt->rclass = FR_F64; break;
    case T_F32: nt->rclass = FR_F32; break;
    case T_BOOL: case T_U8: case T_NOTE: nt->rclass = FR_U8; break;
    case T_I32: case T_ENUM: nt->rclass = FR_I32; break;
    case T_U32: nt->rclass = FR_U32; break;
    case T_INT: case T_U64: nt->rclass = FR_INT; break;
    case T_HANDLE: case T_VOICE: nt->rclass = FR_PTR; break;
    case T_STRUCT:
        if (is_float_pair(r)) { nt->rclass = FR_PAIR; break; }
        return;
    default: return;
    }
    nt->fast = true;
#else
    (void)f;
#endif
}

typedef int64_t (*fast_i)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                          double, double, double, double, double, double, double, double);
typedef double  (*fast_d)(int64_t, int64_t, int64_t, int64_t, int64_t, int64_t,
                          double, double, double, double, double, double, double, double);

static double bits_f32(float f) { double d = 0; memcpy(&d, &f, sizeof f); return d; }

static void fast_call(Ctx *x, Func *f, Code **args, Val *out, unsigned char *ret_mem)
{
    Native *nt = f->native;
    FuncSig *s = f->sig;
    int64_t ir[6];
    double fr[8];
    Obj *rel[14];
    int nrel = 0;
    for (int i = 0; i < s->n; i++) {
        Code *e = args[i];
        int sl = nt->aslot[i];
        switch (nt->aclass[i]) {
        case FA_INT: ir[sl] = e->ev(e, x).i; break;
        case FA_F64: fr[sl] = e->ev(e, x).f; break;
        case FA_F32: fr[sl] = bits_f32((float)e->ev(e, x).f); break;
        case FA_PAIR: { Val v = e->ev(e, x); memcpy(&fr[sl], v.p, 8); break; }
        case FA_STR: {
            Obj *o = e->ev(e, x).p;
            ir[sl] = (int64_t)(intptr_t)(o ? (const char *)o->data : "");
            if (e->owned && o) rel[nrel++] = o;
            break;
        }
        case FA_FUNC: {
            Func *g = e->ev(e, x).p;
            ir[sl] = (int64_t)(intptr_t)(g ? func_c_pointer_sig(x, g, type_unconst(s->params[i])->sig) : NULL);
            break;
        }
        default:
            if (type_unconst(s->params[i])->k == T_PTR) {
                Ptr q = e->pv(e, x);
                ir[sl] = (int64_t)(intptr_t)q.p;
                if (e->owned) obj_release(q.owner);
            } else ir[sl] = (int64_t)(intptr_t)e->ev(e, x).p;
            break;
        }
    }
    x->failed = false;
    switch (nt->rclass) {
    case FR_F64: out->f = ((fast_d)nt->fn)(ir[0], ir[1], ir[2], ir[3], ir[4], ir[5], fr[0], fr[1], fr[2], fr[3], fr[4], fr[5], fr[6], fr[7]); break;
    case FR_F32: case FR_PAIR: {
        double d = ((fast_d)nt->fn)(ir[0], ir[1], ir[2], ir[3], ir[4], ir[5], fr[0], fr[1], fr[2], fr[3], fr[4], fr[5], fr[6], fr[7]);
        if (nt->rclass == FR_F32) { float g; memcpy(&g, &d, sizeof g); out->f = g; }
        else { memcpy(ret_mem, &d, 8); out->p = ret_mem; }
        break;
    }
    default: {
        int64_t r = ((fast_i)nt->fn)(ir[0], ir[1], ir[2], ir[3], ir[4], ir[5], fr[0], fr[1], fr[2], fr[3], fr[4], fr[5], fr[6], fr[7]);
        switch (nt->rclass) {
        case FR_U8: out->i = (uint8_t)r; break;
        case FR_I32: out->i = (int32_t)r; break;
        case FR_U32: out->i = (uint32_t)r; break;
        case FR_PTR: out->p = (void *)(intptr_t)r; break;
        default: out->i = r; break;
        }
    }
    }
    for (int i = 0; i < nrel; i++) obj_release(rel[i]);
    if (x->failed) {
        if (x->trap) longjmp(*x->trap, 1);
        fprintf(stderr, "%s\n", x->err);
    }
}

/* ------------------------------------------------------------------ */
/*  Binding                                                            */
/* ------------------------------------------------------------------ */

static void *self_handle;

bool native_bind(Program *p, Func *f, const char *cname, Diags *d)
{
    f->native = calloc(1, sizeof *f->native);
    if (!strcmp(cname, "cm7i_printf")) { f->native->intrinsic = true; f->native->which = 1; return true; }
    if (!self_handle) self_handle = dlopen(NULL, RTLD_NOW);
    void *fn = dlsym(self_handle ? self_handle : RTLD_DEFAULT, cname);
    if (!fn) fn = dlsym(RTLD_DEFAULT, cname);
    if (!fn) {
        diag(d, f->pos, "the library function %s isn't in this build of cm7", cname);
        return false;
    }
    f->native->fn = fn;
    FuncSig *s = f->sig;
    for (int i = 0; i < s->n; i++) {
        Type *t = type_unconst(s->params[i]);
        if (t->k == T_DURATION || t->k == T_ARRAY) {
            diag(d, f->pos, "%s: a %s can't be passed to C", f->name, t->name);
            return false;
        }
        if (t->k == T_PTR) {
            Type *b = type_unconst(t->base);
            if (b->has_refs && b->k != T_PART && b->k != T_SOUND) {
                diag(d, f->pos, "%s: C can't take a pointer to something holding references", f->name);
                return false;
            }
        }
    }
    classify_fast(f);
    ffi_cif *cif = calloc(1, sizeof *cif);
    ffi_type **at = calloc((size_t)(s->n ? s->n : 1), sizeof *at);
    for (int i = 0; i < s->n; i++) at[i] = ffi_of(s->params[i]);
    ffi_type *rt = type_unconst(s->ret)->k == T_STRING ? &ffi_type_pointer : ffi_of(s->ret);
    if (ffi_prep_cif(cif, FFI_DEFAULT_ABI, (unsigned)s->n, rt, at) != FFI_OK) {
        diag(d, f->pos, "%s: can't call this signature", f->name);
        free(cif); free(at);
        return false;
    }
    f->native->cif = cif;
    f->native->atypes = (void **)at;
    (void)p;
    return true;
}

/* ------------------------------------------------------------------ */
/*  Closures: a Cm7 function as a C function pointer                   */
/* ------------------------------------------------------------------ */

typedef struct Clo {
    Func     *f;
    FuncSig  *csig;            /* what C calls it as */
    ffi_cif   cif;
    ffi_type **at;
    ffi_closure *cl;
    void     *code;
    Program  *prog;
    struct Clo *next;
} Clo;

static Clo *closures;          /* all, for freeing with their program */

static Val from_c(Type *t, const void *m)
{
    Val v;
    v.i = 0;
    t = type_unconst(t);
    switch (t->k) {
    case T_F32: v.f = *(const float *)m; break;
    case T_FLOAT: v.f = *(const double *)m; break;
    case T_BOOL: case T_U8: case T_NOTE: v.i = *(const uint8_t *)m; break;
    case T_I8: v.i = *(const int8_t *)m; break;
    case T_I16: v.i = *(const int16_t *)m; break;
    case T_U16: v.i = *(const uint16_t *)m; break;
    case T_I32: case T_ENUM: v.i = *(const int32_t *)m; break;
    case T_U32: v.i = *(const uint32_t *)m; break;
    case T_INT: case T_U64: v.i = *(const int64_t *)m; break;
    default: v.p = *(void *const *)m; break;
    }
    return v;
}

static Val retype(Val v, Type *from, Type *to)
{
    bool ff = type_is_float(from), tf = type_is_float(to);
    if (ff && !tf && type_is_num(to)) { Val r; r.i = (int64_t)v.f; return r; }
    if (!ff && tf && type_is_num(from)) { Val r; r.f = (double)v.i; return r; }
    return v;
}

static void clo_handler(ffi_cif *cif, void *ret, void **args, void *ud)
{
    Clo *k = ud;
    Func *f = k->f;
    Ctx *x = ctx_current(k->prog);
    Type *crt = type_unconst(k->csig->ret);
    if (ret && crt->k != T_VOID) memset(ret, 0, cif->rtype->size < sizeof(ffi_arg) ? sizeof(ffi_arg) : cif->rtype->size);
    if (x->failed) return;
    Val a[16];
    for (int i = 0; i < f->sig->n && i < 16; i++)
        a[i] = retype(from_c(k->csig->params[i], args[i]), k->csig->params[i], f->sig->params[i]);
    void *saved_voice = x->voice;
    if (f->is_voice) x->voice = a[0].p;
    jmp_buf trap;
    jmp_buf *saved = x->trap;
    x->trap = &trap;
    Type *frt = type_unconst(f->sig->ret);
    unsigned char rmem[frt->size > 0 ? frt->size : 8] __attribute__((aligned(16)));
    if (setjmp(trap)) {
        x->trap = saved;
        x->voice = saved_voice;
        return;                                 /* x->failed is set; the caller reports */
    }
    Val r = call_func(x, f, a, rmem);
    x->trap = saved;
    x->voice = saved_voice;
    if (crt->k == T_VOID) return;
    if (type_is_num(crt)) {
        r = retype(r, frt, crt);
        switch (crt->k) {
        case T_F32: *(float *)ret = (float)r.f; break;
        case T_FLOAT: *(double *)ret = r.f; break;
        case T_U8: case T_BOOL: case T_NOTE: case T_U16: case T_U32: *(ffi_arg *)ret = (ffi_arg)(uint64_t)wrap_int(crt->k, r.i); break;
        default: *(ffi_sarg *)ret = (ffi_sarg)wrap_int(crt->k, r.i); break;
        }
    } else if (crt->k == T_STRUCT) {
        memcpy(ret, rmem, (size_t)crt->size);
    } else {
        *(void **)ret = r.p;
    }
}

void *func_c_pointer_sig(Ctx *x, Func *f, FuncSig *csig)
{
    if (f->native && !f->native->intrinsic) return f->native->fn;
    for (Clo *k = closures; k; k = k->next)
        if (k->f == f && k->csig == csig) return k->code;
    Clo *k = calloc(1, sizeof *k);
    k->f = f;
    k->csig = csig;
    k->prog = x->prog;
    k->at = calloc((size_t)(csig->n ? csig->n : 1), sizeof *k->at);
    for (int i = 0; i < csig->n; i++) k->at[i] = ffi_of(csig->params[i]);
    if (ffi_prep_cif(&k->cif, FFI_DEFAULT_ABI, (unsigned)csig->n, ffi_of(csig->ret), k->at) != FFI_OK)
        rt_error(x, "can't hand %s() to the engine", f->name);
    k->cl = ffi_closure_alloc(sizeof(ffi_closure), &k->code);
    if (!k->cl || ffi_prep_closure_loc(k->cl, &k->cif, clo_handler, k, k->code) != FFI_OK)
        rt_error(x, "can't hand %s() to the engine", f->name);
    k->next = closures;
    closures = k;
    return k->code;
}

void *func_c_pointer(Ctx *x, Func *f) { return func_c_pointer_sig(x, f, f->sig); }

void native_free_closures(Program *p)
{
    Clo **pp = &closures;
    while (*pp) {
        Clo *k = *pp;
        if (k->prog == p) {
            *pp = k->next;
            ffi_closure_free(k->cl);
            free(k->at);
            free(k);
        } else pp = &k->next;
    }
}

/* copy a struct for C, turning its function values into C pointers */
static void struct_to_c(Ctx *x, Type *t, const unsigned char *src, unsigned char *dst)
{
    memcpy(dst, src, (size_t)t->size);
    if (!t->has_fns) return;
    for (int i = 0; i < t->nfields; i++) {
        Type *ft = type_unconst(t->fields[i].t);
        int off = t->fields[i].off;
        if (ft->k == T_FUNC) {
            Func *f = *(Func *const *)(src + off);
            *(void **)(dst + off) = f ? func_c_pointer_sig(x, f, ft->sig) : NULL;
        } else if (ft->k == T_STRUCT && ft->has_fns) {
            struct_to_c(x, ft, src + off, dst + off);
        }
    }
}

/* ------------------------------------------------------------------ */
/*  Calls into C                                                       */
/* ------------------------------------------------------------------ */

static part  empty_part;
static sound empty_sound;

static unsigned char *scratch(Ctx *x, size_t n)
{
    size_t base = (x->sp + 15) & ~(size_t)15;
    if (base + n + 64 > x->size) rt_error(x, "out of stack");
    x->sp = base + n;
    return x->stack + base;
}

/* bytes a value of t takes on the C side */
static size_t c_size(Type *t)
{
    t = type_unconst(t);
    if (t->k == T_PART) return sizeof(part);
    if (t->k == T_SOUND) return sizeof(sound);
    if (t->k == T_STRUCT) return (size_t)t->size;
    return 16;
}

typedef double (*fn_d_d)(double);
typedef double (*fn_d_dd)(double, double);

void native_call(Ctx *x, Func *f, Code **args, int n, Val *out, unsigned char *ret_mem)
{
    Native *nt = f->native;
    FuncSig *s = f->sig;
    size_t saved_sp = x->sp;

    if (nt->fast) { fast_call(x, f, args, out, ret_mem); return; }
    /* fast paths: math */
    if (s->n == 1 && s->ret->k == T_FLOAT && s->params[0]->k == T_FLOAT) {
        double a = args[0]->ev(args[0], x).f;
        out->f = ((fn_d_d)nt->fn)(a);
        return;
    }
    if (s->n == 2 && s->ret->k == T_FLOAT && s->params[0]->k == T_FLOAT && s->params[1]->k == T_FLOAT) {
        double a = args[0]->ev(args[0], x).f, b = args[1]->ev(args[1], x).f;
        out->f = ((fn_d_dd)nt->fn)(a, b);
        return;
    }

    void *av[32];
    Obj *rel[32];
    Ptr relp[32];
    int nrel = 0, nrelp = 0;
    if (n > 32) rt_error(x, "too many arguments for %s()", f->name);
    for (int i = 0; i < s->n; i++) {
        Type *t = type_unconst(s->params[i]);
        Code *e = args[i];
        unsigned char *slot = scratch(x, c_size(t));
        av[i] = slot;
        switch (t->k) {
        case T_PART: case T_SOUND: {
            Obj *o = e->ev(e, x).p;
            bool is_part = t->k == T_PART;
            if (!o) {
                if (is_part) { part p = part_new(0); memcpy(slot, &p, sizeof p); }
                else { sound z = { 0 }; memcpy(slot, &z, sizeof z); }
            } else if (e->owned && o->rc == 1) {
                size_t sz = is_part ? sizeof(part) : sizeof(sound);
                memcpy(slot, o->data, sz);              /* take its buffers */
                memset(o->data, 0, sz);
                obj_release(o);
            } else {
                if (is_part) { part p = part_copy(OBJ_PART_OF(o)); memcpy(slot, &p, sizeof p); }
                else { sound c = sound_copy(OBJ_SOUND_OF(o)); memcpy(slot, &c, sizeof c); }
                if (e->owned) obj_release(o);
            }
            break;
        }
        case T_STRING: {
            Obj *o = e->ev(e, x).p;
            *(const char **)slot = o ? (const char *)o->data : "";
            if (e->owned && o) rel[nrel++] = o;
            break;
        }
        case T_PTR: {
            Ptr q = e->pv(e, x);
            Type *b = type_unconst(t->base);
            void *cp = q.p;
            if (q.p && (b->k == T_PART || b->k == T_SOUND)) {
                Obj **sl = (Obj **)q.p;
                if (t->base->is_const) cp = *sl ? (void *)(*sl)->data : (b->k == T_PART ? (void *)&empty_part : (void *)&empty_sound);
                else cp = obj_unique(sl, b->k == T_PART ? OBJ_PART : OBJ_SOUND)->data;
            }
            *(void **)slot = cp;
            if (e->owned) relp[nrelp++] = q;
            break;
        }
        case T_STRUCT: {
            Val v = e->ev(e, x);
            struct_to_c(x, t, v.p, slot);
            break;
        }
        case T_FUNC: {
            Func *g = e->ev(e, x).p;
            *(void **)slot = g ? func_c_pointer_sig(x, g, t->sig) : NULL;
            break;
        }
        default: {
            Val v = e->ev(e, x);
            switch (t->k) {
            case T_BOOL: case T_U8: case T_NOTE: case T_I8: *(uint8_t *)slot = (uint8_t)v.i; break;
            case T_I16: case T_U16: *(uint16_t *)slot = (uint16_t)v.i; break;
            case T_I32: case T_U32: case T_ENUM: *(uint32_t *)slot = (uint32_t)v.i; break;
            case T_INT: case T_U64: *(int64_t *)slot = v.i; break;
            case T_FLOAT: *(double *)slot = v.f; break;
            case T_F32: *(float *)slot = (float)v.f; break;
            default: *(void **)slot = v.p; break;
            }
        }
        }
    }

    Type *rt = type_unconst(s->ret);
    unsigned char *rbuf = scratch(x, c_size(rt) > 16 ? c_size(rt) : 16);
    x->failed = false;
    ffi_call(nt->cif, FFI_FN(nt->fn), rbuf, av);

    for (int i = 0; i < nrel; i++) obj_release(rel[i]);
    for (int i = 0; i < nrelp; i++) obj_release(relp[i].owner);

    switch (rt->k) {
    case T_VOID: out->i = 0; break;
    case T_PART: out->p = obj_wrap_part(*(part *)rbuf); break;
    case T_SOUND: out->p = obj_wrap_sound(*(sound *)rbuf); break;
    case T_STRING: {
        char *str = *(char **)rbuf;
        out->p = obj_string(str ? str : "", str ? strlen(str) : 0);
        free(str);
        break;
    }
    case T_STRUCT: memcpy(ret_mem, rbuf, (size_t)rt->size); out->p = ret_mem; break;
    case T_F32: out->f = *(float *)rbuf; break;
    case T_FLOAT: out->f = *(double *)rbuf; break;
    case T_BOOL: case T_U8: case T_NOTE: out->i = (uint8_t)*(ffi_arg *)rbuf; break;
    case T_I8: out->i = (int8_t)*(ffi_sarg *)rbuf; break;
    case T_I16: out->i = (int16_t)*(ffi_sarg *)rbuf; break;
    case T_U16: out->i = (uint16_t)*(ffi_arg *)rbuf; break;
    case T_I32: case T_ENUM: out->i = (int32_t)*(ffi_sarg *)rbuf; break;
    case T_U32: out->i = (uint32_t)*(ffi_arg *)rbuf; break;
    case T_INT: case T_U64: out->i = *(int64_t *)rbuf; break;
    default: out->p = *(void **)rbuf; break;
    }
    x->sp = saved_sp;
    if (x->failed) {
        if (x->trap) longjmp(*x->trap, 1);
        fprintf(stderr, "%s\n", x->err);
    }
}

float *voice_memory_for(Ctx *x, int floats) { (void)x; return memory(floats); }

/* ------------------------------------------------------------------ */
/*  Showing values: //show, printf("%v")                               */
/* ------------------------------------------------------------------ */

static size_t put(char *buf, size_t size, size_t at, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static size_t put(char *buf, size_t size, size_t at, const char *fmt, ...)
{
    if (at >= size) return at;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + at, size - at, fmt, ap);
    va_end(ap);
    return n < 0 ? at : at + (size_t)n;
}

static size_t show_into(Ctx *x, Type *t, const void *m, char *buf, size_t size, size_t at, int depth)
{
    t = type_unconst(t);
    if (depth > 3) return put(buf, size, at, "…");
    Val v = load_val(t, m);
    switch (t->k) {
    case T_BOOL: return put(buf, size, at, "%s", v.i ? "true" : "false");
    case T_NOTE: {
        char nm[16];
        return put(buf, size, at, "%s", note_name((note)v.i, nm, sizeof nm));
    }
    case T_F32: case T_FLOAT: return put(buf, size, at, "%g", v.f);
    case T_U64: return put(buf, size, at, "%llu", (unsigned long long)v.u);
    case T_STRING: return put(buf, size, at, "\"%s\"", v.p ? (const char *)((Obj *)v.p)->data : "");
    case T_PART: {
        part *p = v.p ? OBJ_PART_OF((Obj *)v.p) : &empty_part;
        at = put(buf, size, at, "%u note%s · %.2f beats", p->count, p->count == 1 ? "" : "s", p->length / (double)TICKS_PER_BEAT);
        for (uint32_t i = 0; i < p->count && i < 8; i++) {
            char nm[16];
            at = put(buf, size, at, "%s%s", i ? " " : " · ", note_name_edo(p->events[i].pitch, p->events[i].edo, nm, sizeof nm));
        }
        if (p->count > 8) at = put(buf, size, at, " …");
        return at;
    }
    case T_SOUND: {
        sound *s = v.p ? OBJ_SOUND_OF((Obj *)v.p) : &empty_sound;
        float peak = sound_peak(s);
        return put(buf, size, at, "%.2f s · peak %.1f dBFS", (double)s->length / audio.rate, peak > 0 ? 20 * log10(peak) : -120.0);
    }
    case T_DURATION: {
        const double *d = m;
        if (d[1] == 0) return put(buf, size, at, "%gb", d[0]);
        if (d[0] == 0) return put(buf, size, at, "%gs", d[1]);
        return put(buf, size, at, "%gb + %gs", d[0], d[1]);
    }
    case T_PTR: {
        const Ptr *q = m;
        if (!q->p) return put(buf, size, at, "NULL");
        at = put(buf, size, at, "→ ");
        return show_into(x, t->base, q->p, buf, size, at, depth + 1);
    }
    case T_FUNC: return put(buf, size, at, "%s()", v.p ? ((Func *)v.p)->name : "NULL");
    case T_VOICE: case T_HANDLE: return put(buf, size, at, "(%s)", t->name);
    case T_ARRAY: {
        at = put(buf, size, at, "[");
        int n = t->len < 16 ? t->len : 16;
        for (int i = 0; i < n; i++) {
            if (i) at = put(buf, size, at, ", ");
            at = show_into(x, t->base, (const unsigned char *)m + (size_t)i * (size_t)t->base->size, buf, size, at, depth + 1);
        }
        if (t->len > n) at = put(buf, size, at, ", …");
        return put(buf, size, at, "]");
    }
    case T_STRUCT: {
        if (t->name && !strcmp(t->name, "chord")) {
            chord c;
            memcpy(&c, m, sizeof c);
            char nm[48];
            if (!c.count) return put(buf, size, at, "(empty chord)");
            chord_name(&c, nm, sizeof nm);
            at = put(buf, size, at, "%s ·", nm);
            for (int i = 0; i < c.count && i < CHORD_MAX; i++) {
                char nn[16];
                at = put(buf, size, at, " %s", note_name_edo(c.notes[i], c.edo, nn, sizeof nn));
            }
            return at;
        }
        if (t->name && !strcmp(t->name, "scale")) {
            scale sc;
            memcpy(&sc, m, sizeof sc);
            char nm[64];
            return put(buf, size, at, "%s", scale_mode_name(&sc, nm, sizeof nm));
        }
        at = put(buf, size, at, "{ ");
        for (int i = 0; i < t->nfields && i < 12; i++) {
            if (i) at = put(buf, size, at, ", ");
            at = put(buf, size, at, "%s: ", t->fields[i].name);
            at = show_into(x, t->fields[i].t, (const unsigned char *)m + t->fields[i].off, buf, size, at, depth + 1);
        }
        if (t->nfields > 12) at = put(buf, size, at, ", …");
        return put(buf, size, at, " }");
    }
    default:
        return put(buf, size, at, "%lld", (long long)v.i);
    }
}

void show_value(Ctx *x, Type *t, const void *mem, char *buf, size_t size)
{
    buf[0] = 0;
    show_into(x, t, mem, buf, size, 0, 0);
}

void ex_show_hook(Code *c, Ctx *x)
{
    Program *p = x->prog;
    if (!p->show_hook) return;
    Code *lv = c->c;
    void *m = lv->ad(lv, x, NULL);
    char text[512];
    show_value(x, lv->t, m, text, sizeof text);
    p->show_hook(p->show_ctx, c->line, (const char *)c->p, text);
}

/* ------------------------------------------------------------------ */
/*  printf / print                                                     */
/* ------------------------------------------------------------------ */

Val ev_printf(Code *c, Ctx *x)
{
    Val r;
    r.i = 0;
    if (c->n < 1) return r;
    Obj *fo = c->list[0]->ev(c->list[0], x).p;
    const char *f = fo ? (const char *)fo->data : "";
    char out[4096];
    size_t at = 0;
    int ai = 1;
    while (*f && at < sizeof out - 1) {
        if (*f != '%') { out[at++] = *f++; continue; }
        if (f[1] == '%') { out[at++] = '%'; f += 2; continue; }
        /* %[flags][width][.prec][length]conv */
        char spec[32];
        size_t sl = 0;
        spec[sl++] = *f++;
        while (*f && strchr("-+ #0123456789.*", *f) && sl < 20) spec[sl++] = *f++;
        while (*f && strchr("hlLzjt", *f)) f++;               /* lengths: Cm7 knows the types */
        char conv = *f ? *f++ : 'v';
        if (ai >= c->n) { at = put(out, sizeof out, at, "(missing)"); continue; }
        Code *e = c->list[ai++];
        Type *t = type_unconst(e->t);
        if (conv == 'v' || (conv == 's' && t->k != T_STRING)) {
            /* any value, shown the way //show shows it */
            unsigned char tmp[16];
            const void *m;
            if (t->k == T_PTR) { Ptr q = e->pv(e, x); memcpy(tmp, &q.p, sizeof q.p); m = &q; at = put(out, sizeof out, at, "%s", q.p ? "(pointer)" : "NULL"); continue; }
            Val v = e->ev(e, x);
            if (type_is_scalar(t)) { store_val(t, tmp, v); m = tmp; } else m = v.p;
            char text[1024];
            show_value(x, t, m, text, sizeof text);
            at = put(out, sizeof out, at, "%s", text);
            continue;
        }
        Val v = e->ev(e, x);
        if (strchr("diouxXc", conv)) {
            int64_t iv = type_is_float(t) ? (int64_t)v.f : v.i;
            spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = conv == 'i' ? 'd' : conv; spec[sl] = 0;
            if (conv == 'c') { spec[sl - 3] = 'c'; spec[sl - 2] = 0; at = put(out, sizeof out, at, spec, (int)iv); }
            else at = put(out, sizeof out, at, spec, (long long)iv);
        } else if (strchr("fFeEgGaA", conv)) {
            double dv = type_is_float(t) ? v.f : (double)v.i;
            spec[sl++] = conv; spec[sl] = 0;
            at = put(out, sizeof out, at, spec, dv);
        } else if (conv == 's') {
            spec[sl++] = 's'; spec[sl] = 0;
            at = put(out, sizeof out, at, spec, v.p ? (const char *)((Obj *)v.p)->data : "");
        } else {
            at = put(out, sizeof out, at, "%%%c", conv);
        }
        if (e->owned && type_is_ref(t)) obj_release(v.p);
    }
    if (at >= sizeof out) at = sizeof out - 1;
    out[at] = 0;
    if (x->prog->print_hook) x->prog->print_hook(x->prog->print_ctx, out);
    else { fputs(out, stdout); fflush(stdout); }
    if (c->list[0]->owned) obj_release(fo);
    r.i = (int64_t)at;
    return r;
}

/* ------------------------------------------------------------------ */
/*  Small C helpers the prelude declares (strings for Cm7)             */
/* ------------------------------------------------------------------ */

char *cm7l_chord_name(const chord *c) { char b[64]; chord_name(c, b, sizeof b); return strdup(b); }
char *cm7l_note_name(note n, uint8_t edo) { char b[32]; note_name_edo(n, edo, b, sizeof b); return strdup(b); }
char *cm7l_interval_name(int steps, uint8_t edo) { char b[32]; interval_name(steps, edo, b, sizeof b); return strdup(b); }
char *cm7l_scale_name(const scale *s) { char b[64]; scale_mode_name(s, b, sizeof b); return strdup(b); }
