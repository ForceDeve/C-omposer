/*
 * run.c — running checked Cm7 code: objects, memory, every operation.
 *
 * check.c builds a tree of Code nodes and picks, for each, the function
 * here that runs it (ev_* for values, ad_* for places, pv_* for pointers,
 * ex_* for statements), specialised by type, so running is just following
 * function pointers.
 */
#include "run.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  Objects                                                            */
/* ------------------------------------------------------------------ */

Obj *obj_new(ObjKind k, size_t payload, Type *t)
{
    Obj *o = calloc(1, sizeof *o + payload);
    if (!o) abort();
    o->rc = 1;
    o->kind = (uint8_t)k;
    o->t = t;
    o->size = payload;
    return o;
}

void obj_retain(Obj *o) { if (o && o->rc > 0) o->rc++; }

void obj_release(Obj *o)
{
    if (!o || o->rc < 0) return;
    if (--o->rc > 0) return;
    switch (o->kind) {
    case OBJ_BOX:   if (o->t && o->t->has_refs) val_release(o->t, o->data); break;
    case OBJ_PART:  part_free(OBJ_PART_OF(o)); break;
    case OBJ_SOUND: sound_free(OBJ_SOUND_OF(o)); break;
    default: break;
    }
    free(o);
}

Obj *obj_string(const char *s, size_t len)
{
    Obj *o = obj_new(OBJ_STRING, len + 1, NULL);
    memcpy(o->data, s, len);
    o->data[len] = 0;
    return o;
}

Obj *obj_part_new(void)  { return obj_new(OBJ_PART, sizeof(part), NULL); }
Obj *obj_sound_new(void) { return obj_new(OBJ_SOUND, sizeof(sound), NULL); }

Obj *obj_wrap_part(part p)   { Obj *o = obj_part_new();  *OBJ_PART_OF(o) = p;  return o; }
Obj *obj_wrap_sound(sound s) { Obj *o = obj_sound_new(); *OBJ_SOUND_OF(o) = s; return o; }

/* Make *slot a part/sound nobody else shares, creating an empty one if
 * there is none yet (a zero part is an empty part). */
Obj *obj_unique(Obj **slot, ObjKind k)
{
    Obj *o = *slot;
    if (!o) {
        o = k == OBJ_PART ? obj_part_new() : obj_sound_new();
        if (k == OBJ_PART) *OBJ_PART_OF(o) = part_new(0);
        *slot = o;
        return o;
    }
    if (o->rc == 1) return o;
    Obj *c = k == OBJ_PART ? obj_wrap_part(part_copy(OBJ_PART_OF(o))) : obj_wrap_sound(sound_copy(OBJ_SOUND_OF(o)));
    obj_release(o);
    *slot = c;
    return c;
}

void val_retain(Type *t, void *mem)
{
    if (!t->has_refs) return;
    switch (t->k) {
    case T_STRING: case T_PART: case T_SOUND: obj_retain(*(Obj **)mem); break;
    case T_PTR: obj_retain(((Ptr *)mem)->owner); break;
    case T_ARRAY:
        for (int i = 0; i < t->len; i++) val_retain(t->base, (unsigned char *)mem + (size_t)i * (size_t)t->base->size);
        break;
    case T_STRUCT:
        for (int i = 0; i < t->nfields; i++) val_retain(t->fields[i].t, (unsigned char *)mem + t->fields[i].off);
        break;
    default: break;
    }
}

void val_release(Type *t, void *mem)
{
    if (!t->has_refs) return;
    switch (t->k) {
    case T_STRING: case T_PART: case T_SOUND: obj_release(*(Obj **)mem); *(Obj **)mem = NULL; break;
    case T_PTR: obj_release(((Ptr *)mem)->owner); memset(mem, 0, sizeof(Ptr)); break;
    case T_ARRAY:
        for (int i = 0; i < t->len; i++) val_release(t->base, (unsigned char *)mem + (size_t)i * (size_t)t->base->size);
        break;
    case T_STRUCT:
        for (int i = 0; i < t->nfields; i++) val_release(t->fields[i].t, (unsigned char *)mem + t->fields[i].off);
        break;
    default: break;
    }
}

/* ------------------------------------------------------------------ */
/*  Errors and contexts                                                */
/* ------------------------------------------------------------------ */

void rt_error(Ctx *x, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char msg[400];
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    snprintf(x->err, sizeof x->err, "%s:%d: %s", x->prog && x->prog->file ? x->prog->file : "?", x->line, msg);
    x->failed = true;
    if (x->trap) longjmp(*x->trap, 1);
    fprintf(stderr, "%s\n", x->err);
    abort();
}

#define STACK_SIZE (8u << 20)

void ctx_init(Ctx *x, Program *p)
{
    memset(x, 0, sizeof *x);
    x->prog = p;
    x->size = STACK_SIZE;
    x->stack = malloc(x->size);
    if (!x->stack) abort();
    x->fp = x->stack;
    x->serial = p ? p->serial : 0;
    if (p && p->nmemo > 0) {
        x->memo = calloc((size_t)p->nmemo, 4 * sizeof *x->memo);
        if (x->memo) x->nmemo = p->nmemo;
    }
}

void ctx_free(Ctx *x) { free(x->stack); x->stack = NULL; free(x->memo); x->memo = NULL; x->nmemo = 0; }

/* A few contexts per thread, most recent first: render threads play the
 * voices of several programs at once (live play runs its own copy of the
 * song while the editor renders //viz panels from another). */
#define CTX_CACHE 4
static __thread Ctx *tls_ctx[CTX_CACHE];

Ctx *ctx_current(Program *p)
{
    Ctx *x = tls_ctx[0];
    if (x && x->prog == p && x->serial == p->serial) return x;
    int i;
    for (i = 1; i < CTX_CACHE; i++) {
        x = tls_ctx[i];
        if (x && x->prog == p && x->serial == p->serial) break;
    }
    if (i == CTX_CACHE) {                       /* a new one, in place of the oldest */
        i = CTX_CACHE - 1;
        if (tls_ctx[i]) { ctx_free(tls_ctx[i]); free(tls_ctx[i]); }
        x = malloc(sizeof *x);
        if (!x) abort();
        ctx_init(x, p);
    }
    memmove(tls_ctx + 1, tls_ctx, (size_t)i * sizeof *tls_ctx);
    tls_ctx[0] = x;
    return x;
}

void ctx_forget_thread(void)
{
    for (int i = 0; i < CTX_CACHE; i++) {
        if (tls_ctx[i]) { ctx_free(tls_ctx[i]); free(tls_ctx[i]); }
        tls_ctx[i] = NULL;
    }
}

/* ------------------------------------------------------------------ */
/*  Loads and stores by type                                           */
/* ------------------------------------------------------------------ */

Val load_val(Type *t, const void *m)
{
    Val v;
    switch (t->k) {
    case T_BOOL: case T_U8: case T_NOTE: v.i = *(const uint8_t *)m; break;
    case T_I8:  v.i = *(const int8_t *)m; break;
    case T_I16: v.i = *(const int16_t *)m; break;
    case T_U16: v.i = *(const uint16_t *)m; break;
    case T_I32: case T_ENUM: v.i = *(const int32_t *)m; break;
    case T_U32: v.i = *(const uint32_t *)m; break;
    case T_INT: case T_U64: v.i = *(const int64_t *)m; break;
    case T_FLOAT: v.f = *(const double *)m; break;
    case T_F32: v.f = *(const float *)m; break;
    case T_STRING: case T_PART: case T_SOUND: case T_FUNC: case T_VOICE: case T_HANDLE:
        v.p = *(void *const *)m; break;
    default: v.p = (void *)m; break;     /* aggregates: their address */
    }
    return v;
}

void store_val(Type *t, void *m, Val v)
{
    switch (t->k) {
    case T_BOOL: *(uint8_t *)m = v.i != 0; break;
    case T_U8: case T_NOTE: case T_I8: *(uint8_t *)m = (uint8_t)v.i; break;
    case T_I16: case T_U16: *(uint16_t *)m = (uint16_t)v.i; break;
    case T_I32: case T_U32: case T_ENUM: *(uint32_t *)m = (uint32_t)v.i; break;
    case T_INT: case T_U64: *(int64_t *)m = v.i; break;
    case T_FLOAT: *(double *)m = v.f; break;
    case T_F32: *(float *)m = (float)v.f; break;
    case T_STRING: case T_PART: case T_SOUND: case T_FUNC: case T_VOICE: case T_HANDLE:
        *(void **)m = v.p; break;
    default: memcpy(m, v.p, (size_t)t->size); break;
    }
}

/* wrap an int64 result to the width of an integer type */
int64_t wrap_int(TypeKind k, int64_t v)
{
    switch (k) {
    case T_BOOL: return v != 0;
    case T_I8:  return (int8_t)v;
    case T_U8: case T_NOTE: return (uint8_t)v;
    case T_I16: return (int16_t)v;
    case T_U16: return (uint16_t)v;
    case T_I32: case T_ENUM: return (int32_t)v;
    case T_U32: return (uint32_t)v;
    default: return v;
    }
}

/* Store the value of expression e (already of type t) into fresh memory m. */
void init_from(Ctx *x, Code *e, Type *t, void *m)
{
    switch (t->k) {
    case T_PTR: {
        Ptr q = e->pv(e, x);
        if (!e->owned) obj_retain(q.owner);
        *(Ptr *)m = q;
        return;
    }
    case T_STRING: case T_PART: case T_SOUND: {
        Val v = e->ev(e, x);
        if (!e->owned) obj_retain(v.p);
        *(void **)m = v.p;
        return;
    }
    case T_ARRAY: case T_STRUCT: case T_DURATION: {
        Val v = e->ev(e, x);
        if (v.p != m) memmove(m, v.p, (size_t)t->size);
        if (!e->owned) val_retain(t, m);
        return;
    }
    default:
        store_val(t, m, e->ev(e, x));
        return;
    }
}

/* ------------------------------------------------------------------ */
/*  Constants and variables                                            */
/* ------------------------------------------------------------------ */

Val ev_const(Code *c, Ctx *x) { (void)x; return c->k; }

#define LOADERS(K, CT, FIELD)                                                          \
    Val ev_lload_##K(Code *c, Ctx *x) { Val v; v.FIELD = *(CT *)(x->fp + c->off); return v; } \
    Val ev_gload_##K(Code *c, Ctx *x) { (void)x; Val v; v.FIELD = *(CT *)c->p; return v; }
LOADERS(u8, uint8_t, i)
LOADERS(i8, int8_t, i)
LOADERS(i16, int16_t, i)
LOADERS(u16, uint16_t, i)
LOADERS(i32, int32_t, i)
LOADERS(u32, uint32_t, i)
LOADERS(i64, int64_t, i)
LOADERS(f64, double, f)
LOADERS(ptr, void *, p)
Val ev_lload_f32(Code *c, Ctx *x) { Val v; v.f = *(float *)(x->fp + c->off); return v; }
Val ev_gload_f32(Code *c, Ctx *x) { (void)x; Val v; v.f = *(float *)c->p; return v; }

Val ev_lagg(Code *c, Ctx *x) { Val v; v.p = x->fp + c->off; return v; }
Val ev_gagg(Code *c, Ctx *x) { (void)x; Val v; v.p = c->p; return v; }

/* a place read through its own address function */
Val ev_load_self(Code *c, Ctx *x) { return load_val(c->t, c->ad(c, x, NULL)); }

/* any place: address it, then load */
Val ev_load(Code *c, Ctx *x)
{
    void *m = c->a->ad(c->a, x, NULL);
    return load_val(c->t, m);
}

void *ad_local(Code *c, Ctx *x, Ptr *out)
{
    void *m = x->fp + c->off;
    if (out) { out->owner = NULL; out->lo = out->hi = 0; }
    return m;
}

void *ad_global(Code *c, Ctx *x, Ptr *out)
{
    (void)x;
    if (out) { out->owner = NULL; out->lo = out->hi = 0; }
    return c->p;
}

/* a boxed local: its frame slot holds the box */
void *ad_box(Code *c, Ctx *x, Ptr *out)
{
    Obj *b = *(Obj **)(x->fp + c->off);
    if (!b) rt_error(x, "internal: variable used before its declaration");
    if (out) { out->owner = b; out->lo = out->hi = 0; }
    return b->data;
}

/* `keep` local of a voice: per-note memory, address in a frame slot */
void *ad_keep(Code *c, Ctx *x, Ptr *out)
{
    unsigned char *base = *(unsigned char **)(x->fp + c->off2);
    if (!base) rt_error(x, "'keep' variables only keep their value inside a voice");
    if (out) { out->owner = NULL; out->lo = out->hi = 0; }
    return base + c->off;
}

void *ad_member(Code *c, Ctx *x, Ptr *out)
{
    unsigned char *m = c->a->ad(c->a, x, out);
    if (out) out->lo = out->hi = 0;
    return m + c->off;
}

/* member of a value that isn't a place (a call's result): its address in the temp */
void *ad_rmember(Code *c, Ctx *x, Ptr *out)
{
    Val v = c->a->ev(c->a, x);
    if (out) { out->owner = NULL; out->lo = out->hi = 0; }
    return (unsigned char *)v.p + c->off;
}

void *ad_index(Code *c, Ctx *x, Ptr *out)
{
    unsigned char *m = c->a->ad(c->a, x, out);
    int64_t i = c->b->ev(c->b, x).i;
    int64_t len = c->a->t->len;
    if (i < 0 || i >= len) rt_error(x, "index %lld is outside the array (0 .. %lld)", (long long)i, (long long)len - 1);
    if (out) { out->lo = (int32_t)i; out->hi = (int32_t)(len - 1 - i); }
    return m + i * c->off;
}

/* index into an array value that isn't a place */
void *ad_rindex(Code *c, Ctx *x, Ptr *out)
{
    unsigned char *m = c->a->ev(c->a, x).p;
    int64_t i = c->b->ev(c->b, x).i;
    int64_t len = c->a->t->len;
    if (i < 0 || i >= len) rt_error(x, "index %lld is outside the array (0 .. %lld)", (long long)i, (long long)len - 1);
    if (out) { out->owner = NULL; out->lo = (int32_t)i; out->hi = (int32_t)(len - 1 - i); }
    return m + i * c->off;
}

void *ad_pindex(Code *c, Ctx *x, Ptr *out)
{
    Ptr q = c->a->pv(c->a, x);
    int64_t i = c->b->ev(c->b, x).i;
    if (!q.p) rt_error(x, "indexing a NULL pointer");
    if (i < -q.lo || i > q.hi)
        rt_error(x, "index %lld is outside what this pointer points into (%d .. %d)", (long long)i, -q.lo, q.hi);
    if (out) { out->owner = q.owner; out->lo = (int32_t)(q.lo + i); out->hi = (int32_t)(q.hi - i); }
    if (c->a->owned) obj_release(q.owner);
    return q.p + i * c->off;
}

void *ad_deref(Code *c, Ctx *x, Ptr *out)
{
    Ptr q = c->a->pv(c->a, x);
    if (!q.p) rt_error(x, "following a NULL pointer");
    if (out) *out = q;
    if (c->a->owned) obj_release(q.owner);
    return q.p;
}

void *ad_arrow(Code *c, Ctx *x, Ptr *out)
{
    Ptr q = c->a->pv(c->a, x);
    if (!q.p) rt_error(x, "following a NULL pointer (->%s)", (const char *)c->p);
    if (out) { out->owner = q.owner; out->lo = out->hi = 0; }
    if (c->a->owned) obj_release(q.owner);
    return q.p + c->off;
}

void *ad_vmember(Code *c, Ctx *x, Ptr *out)
{
    unsigned char *v = c->a->ev(c->a, x).p;
    if (!v) rt_error(x, "this voice isn't playing (voice used outside a voice function?)");
    if (out) { out->owner = NULL; out->lo = out->hi = 0; }
    return v + c->off;
}

static void sound_ready(Ctx *x, Obj *o, int64_t field);

/* sound.l[i] / sound.r[i]: the samples, through the object */
void *ad_sample(Code *c, Ctx *x, Ptr *out)
{
    Obj **slot = c->a->ad(c->a, x, NULL);
    int64_t i = c->b->ev(c->b, x).i;
    Obj *o = c->op ? obj_unique(slot, OBJ_SOUND) : *slot;    /* writing: unshare first */
    sound_ready(x, o, -1);
    sound *s = o ? OBJ_SOUND_OF(o) : NULL;
    uint32_t n = s ? s->frames : 0;
    if (i < 0 || (uint64_t)i >= n) rt_error(x, "sample %lld is outside the sound (0 .. %d)", (long long)i, (int)n - 1);
    if (out) { out->owner = o; out->lo = (int32_t)i; out->hi = (int32_t)(n - 1 - i); }
    return (c->off ? s->r : s->l) + i;
}

/* part.events[i] */
void *ad_event(Code *c, Ctx *x, Ptr *out)
{
    Obj **slot = c->a->ad(c->a, x, NULL);
    int64_t i = c->b->ev(c->b, x).i;
    Obj *o = c->op ? obj_unique(slot, OBJ_PART) : *slot;
    part *p = o ? OBJ_PART_OF(o) : NULL;
    uint32_t n = p ? p->count : 0;
    if (i < 0 || (uint64_t)i >= n) rt_error(x, "note %lld is outside the part (0 .. %d)", (long long)i, (int)n - 1);
    if (out) { out->owner = o; out->lo = (int32_t)i; out->hi = (int32_t)(n - 1 - i); }
    return p->events + i;
}

/* part.count / part.length / sound.frames ...: a field of the engine struct inside */
/* A sound that is still a recipe gets its samples before anyone looks at
 * them (its musical length is known without rendering). */
static void sound_ready(Ctx *x, Obj *o, int64_t field)
{
    if (!o || o->kind != OBJ_SOUND || field == (int64_t)offsetof(sound_t, length)) return;
    sound_t *s = OBJ_SOUND_OF(o);
    if (s->node && !sound_materialize(s)) rt_error(x, "this sound couldn't be rendered");
}

Val ev_objfield(Code *c, Ctx *x)
{
    Val v = c->a->ev(c->a, x);
    Obj *o = v.p;
    Val r;
    r.i = 0;
    sound_ready(x, o, c->off);
    if (o) r = load_val(c->t, o->data + c->off);
    if (c->a->owned) obj_release(o);
    return r;
}

void *ad_objfield(Code *c, Ctx *x, Ptr *out)
{
    Obj **slot = c->a->ad(c->a, x, NULL);
    Obj *o = obj_unique(slot, c->op);
    sound_ready(x, o, -1);                   /* writing any field: samples first */
    if (out) { out->owner = o; out->lo = out->hi = 0; }
    return o->data + c->off;
}

/* ------------------------------------------------------------------ */
/*  Pointers                                                           */
/* ------------------------------------------------------------------ */

Ptr pv_null(Code *c, Ctx *x) { (void)c; (void)x; Ptr q = { 0 }; return q; }

Ptr pv_addr(Code *c, Ctx *x)
{
    Ptr q = { 0 };
    q.p = c->a->ad(c->a, x, &q);
    return q;
}

/* an array, used as a pointer to its first element */
Ptr pv_decay(Code *c, Ctx *x)
{
    Ptr q = { 0 };
    q.p = c->a->ad(c->a, x, &q);
    q.lo = 0;
    q.hi = c->a->t->len - 1;
    return q;
}

Ptr pv_load(Code *c, Ctx *x)
{
    Ptr *m = c->a->ad(c->a, x, NULL);
    return *m;
}

Ptr pv_lload(Code *c, Ctx *x) { return *(Ptr *)(x->fp + c->off); }
Ptr pv_gload(Code *c, Ctx *x) { (void)x; return *(Ptr *)c->p; }

Ptr pv_cond(Code *c, Ctx *x)
{
    return c->a->ev(c->a, x).i ? c->b->pv(c->b, x) : c->c->pv(c->c, x);
}

Ptr pv_assign(Code *c, Ctx *x)
{
    Ptr *m = c->a->ad(c->a, x, NULL);
    Ptr q = c->b->pv(c->b, x);
    if (!c->b->owned) obj_retain(q.owner);
    obj_release(m->owner);
    *m = q;
    return q;
}

/* pointer from an aggregate temp (a struct returned by value): reading only */
Ptr pv_agg(Code *c, Ctx *x)
{
    Ptr q = { 0 };
    q.p = c->a->ev(c->a, x).p;
    return q;
}

Val ev_ptr_eq(Code *c, Ctx *x)
{
    Ptr a = c->a->pv(c->a, x), b = c->b->pv(c->b, x);
    Val v;
    v.i = (a.p == b.p) == (c->op == P_EQ);
    return v;
}

Val ev_ptr_bool(Code *c, Ctx *x) { Val v; v.i = c->a->pv(c->a, x).p != NULL; return v; }

/* ------------------------------------------------------------------ */
/*  Arithmetic                                                         */
/* ------------------------------------------------------------------ */

#define DIV0(x, b) do { if ((b) == 0) rt_error(x, "division by zero"); } while (0)

/* int (64-bit) */
Val ev_add_i(Code *c, Ctx *x) { Val v; v.i = (int64_t)((uint64_t)c->a->ev(c->a, x).i + (uint64_t)c->b->ev(c->b, x).i); return v; }
Val ev_sub_i(Code *c, Ctx *x) { Val v; v.i = (int64_t)((uint64_t)c->a->ev(c->a, x).i - (uint64_t)c->b->ev(c->b, x).i); return v; }
Val ev_mul_i(Code *c, Ctx *x) { Val v; v.i = (int64_t)((uint64_t)c->a->ev(c->a, x).i * (uint64_t)c->b->ev(c->b, x).i); return v; }
Val ev_div_i(Code *c, Ctx *x)
{
    int64_t a = c->a->ev(c->a, x).i, b = c->b->ev(c->b, x).i;
    DIV0(x, b);
    Val v;
    v.i = (b == -1) ? (int64_t)(0 - (uint64_t)a) : a / b;
    return v;
}
Val ev_mod_i(Code *c, Ctx *x)
{
    int64_t a = c->a->ev(c->a, x).i, b = c->b->ev(c->b, x).i;
    DIV0(x, b);
    Val v;
    v.i = (b == -1) ? 0 : a % b;
    return v;
}

/* float (64-bit) */
Val ev_add_f(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f + c->b->ev(c->b, x).f; return v; }
Val ev_sub_f(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f - c->b->ev(c->b, x).f; return v; }
Val ev_mul_f(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f * c->b->ev(c->b, x).f; return v; }
Val ev_div_f(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f / c->b->ev(c->b, x).f; return v; }

/* everything else: one function per operator, the type in c->op2 */
Val arith(Ctx *x, int op, TypeKind k, Val a, Val b)
{
    Val v;
    bool fl = k == T_FLOAT || k == T_F32;
    bool uns = k == T_U8 || k == T_U16 || k == T_U32 || k == T_U64 || k == T_NOTE || k == T_BOOL;
    if (fl) {
        switch (op) {
        case '+': v.f = a.f + b.f; return v;
        case '-': v.f = a.f - b.f; return v;
        case '*': v.f = a.f * b.f; return v;
        case '/': v.f = a.f / b.f; return v;
        case '%': v.f = fmod(a.f, b.f); return v;
        }
    }
    uint64_t ua = a.u, ub = b.u;
    switch (op) {
    case '+': v.u = ua + ub; break;
    case '-': v.u = ua - ub; break;
    case '*': v.u = ua * ub; break;
    case '/':
        DIV0(x, b.i);
        if (uns) v.u = (k == T_U64 ? ua : (uint64_t)a.i) / (k == T_U64 ? ub : (uint64_t)b.i);
        else v.i = b.i == -1 ? (int64_t)(0 - ua) : a.i / b.i;
        break;
    case '%':
        DIV0(x, b.i);
        if (uns) v.u = (k == T_U64 ? ua : (uint64_t)a.i) % (k == T_U64 ? ub : (uint64_t)b.i);
        else v.i = b.i == -1 ? 0 : a.i % b.i;
        break;
    case '&': v.u = ua & ub; break;
    case '|': v.u = ua | ub; break;
    case '^': v.u = ua ^ ub; break;
    case P_SHL: v.u = (b.i < 0 || b.i > 63) ? 0 : ua << b.i; break;
    case P_SHR:
        if (b.i < 0 || b.i > 63) v.i = uns || a.i >= 0 ? 0 : -1;
        else if (uns) v.u = ua >> b.i;
        else v.i = a.i >> b.i;
        break;
    default: v.u = 0;
    }
    v.i = wrap_int(k, v.i);
    return v;
}

Val ev_arith(Code *c, Ctx *x)
{
    Val a = c->a->ev(c->a, x), b = c->b->ev(c->b, x);
    return arith(x, c->op, (TypeKind)c->off2, a, b);
}

Val ev_cmp(Code *c, Ctx *x)
{
    Val a = c->a->ev(c->a, x), b = c->b->ev(c->b, x);
    TypeKind k = (TypeKind)c->off2;
    int r;
    if (k == T_FLOAT) r = a.f < b.f ? -1 : a.f > b.f ? 1 : a.f == b.f ? 0 : 2;
    else if (k == T_U64) r = a.u < b.u ? -1 : a.u > b.u;
    else if (k == T_STRING || k == T_FUNC || k == T_VOICE || k == T_HANDLE) {
        if (k == T_STRING) {
            const char *sa = a.p ? (const char *)((Obj *)a.p)->data : "";
            const char *sb = b.p ? (const char *)((Obj *)b.p)->data : "";
            r = strcmp(sa, sb);
            r = r < 0 ? -1 : r > 0;
            if (c->a->owned) obj_release(a.p);
            if (c->b->owned) obj_release(b.p);
        } else r = a.p == b.p ? 0 : 1;
    } else r = a.i < b.i ? -1 : a.i > b.i;
    Val v;
    switch (c->op) {
    case '<': v.i = r == -1; break;
    case '>': v.i = r == 1; break;
    case P_LE: v.i = r == -1 || r == 0; break;
    case P_GE: v.i = r == 1 || r == 0; break;
    case P_EQ: v.i = r == 0; break;
    default: v.i = r != 0; break;     /* P_NE (NaN: true) */
    }
    return v;
}


Val ev_neg_i(Code *c, Ctx *x) { Val v; v.i = wrap_int((TypeKind)c->off2, (int64_t)(0 - c->a->ev(c->a, x).u)); return v; }
Val ev_neg_f(Code *c, Ctx *x) { Val v; v.f = -c->a->ev(c->a, x).f; return v; }
Val ev_not(Code *c, Ctx *x)   { Val v; v.i = !c->a->ev(c->a, x).i; return v; }
Val ev_bitnot(Code *c, Ctx *x){ Val v; v.i = wrap_int((TypeKind)c->off2, ~c->a->ev(c->a, x).i); return v; }

Val ev_and(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).i && c->b->ev(c->b, x).i; return v; }
Val ev_or(Code *c, Ctx *x)  { Val v; v.i = c->a->ev(c->a, x).i || c->b->ev(c->b, x).i; return v; }

Val ev_cond(Code *c, Ctx *x) { return c->a->ev(c->a, x).i ? c->b->ev(c->b, x) : c->c->ev(c->c, x); }

Val ev_comma(Code *c, Ctx *x)
{
    discard(x, c->a);
    return c->b->ev(c->b, x);
}

/* conversions */
Val ev_i2f(Code *c, Ctx *x) { Val v; v.f = (double)c->a->ev(c->a, x).i; return v; }
Val ev_u2f(Code *c, Ctx *x) { Val v; v.f = (double)c->a->ev(c->a, x).u; return v; }
Val ev_f2i(Code *c, Ctx *x)
{
    double f = c->a->ev(c->a, x).f;
    Val v;
    if (f != f) v.i = 0;
    else if (f >= 9.2233720368547758e18) v.i = INT64_MAX;
    else if (f <= -9.2233720368547758e18) v.i = INT64_MIN;
    else v.i = (int64_t)f;
    v.i = wrap_int((TypeKind)c->off2, v.i);
    return v;
}
Val ev_i2i(Code *c, Ctx *x) { Val v; v.i = wrap_int((TypeKind)c->off2, c->a->ev(c->a, x).i); return v; }
Val ev_f2b(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).f != 0; return v; }
Val ev_i2b(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).i != 0; return v; }
Val ev_ref2b(Code *c, Ctx *x)
{
    Val a = c->a->ev(c->a, x);
    Val v;
    v.i = a.p != NULL;
    if (c->a->owned) obj_release(a.p);
    return v;
}
Val ev_f2f32(Code *c, Ctx *x) { Val v; v.f = (float)c->a->ev(c->a, x).f; return v; }

/* durations: { beats, seconds } */
typedef struct { double beats, secs; } Dur;

static Dur *dur_tmp(Code *c, Ctx *x) { return (Dur *)(x->fp + c->off); }

Val ev_dur_add(Code *c, Ctx *x)
{
    Dur *a = c->a->ev(c->a, x).p, *b = c->b->ev(c->b, x).p, *r = dur_tmp(c, x);
    double s = c->op == '-' ? -1 : 1;
    Dur t = { a->beats + s * b->beats, a->secs + s * b->secs };
    *r = t;
    Val v; v.p = r; return v;
}

Val ev_dur_scale(Code *c, Ctx *x)
{
    Dur *a = c->a->ev(c->a, x).p;
    double k = c->b->ev(c->b, x).f, *dummy = NULL; (void)dummy;
    Dur *r = dur_tmp(c, x);
    if (c->op == '/') { if (k == 0) rt_error(x, "division by zero"); k = 1 / k; }
    Dur t = { a->beats * k, a->secs * k };
    *r = t;
    Val v; v.p = r; return v;
}

Val ev_dur_neg(Code *c, Ctx *x)
{
    Dur *a = c->a->ev(c->a, x).p, *r = dur_tmp(c, x);
    Dur t = { -a->beats, -a->secs };
    *r = t;
    Val v; v.p = r; return v;
}

double dur_seconds(const Dur *d) { return d->secs + d->beats * 60.0 / audio_bpm_now(); }
double dur_ticks(const Dur *d) { return d->beats * TICKS_PER_BEAT + d->secs * audio_bpm_now() / 60.0 * TICKS_PER_BEAT; }

Val ev_dur_ticks(Code *c, Ctx *x)
{
    Dur *a = c->a->ev(c->a, x).p;
    Val v;
    v.i = wrap_int((TypeKind)c->off2, (int64_t)llround(dur_ticks(a)));
    return v;
}
Val ev_dur_secs(Code *c, Ctx *x) { Val v; v.f = dur_seconds(c->a->ev(c->a, x).p); return v; }
Val ev_dur_div(Code *c, Ctx *x)
{
    double a = dur_ticks(c->a->ev(c->a, x).p), b = dur_ticks(c->b->ev(c->b, x).p);
    if (b == 0) rt_error(x, "division by a zero duration");
    Val v; v.f = a / b; return v;
}
Val ev_dur_cmp(Code *c, Ctx *x)
{
    double a = dur_ticks(c->a->ev(c->a, x).p), b = dur_ticks(c->b->ev(c->b, x).p);
    Val v;
    switch (c->op) {
    case '<': v.i = a < b; break;
    case '>': v.i = a > b; break;
    case P_LE: v.i = a <= b; break;
    case P_GE: v.i = a >= b; break;
    case P_EQ: v.i = fabs(a - b) < 1e-9; break;
    default: v.i = fabs(a - b) >= 1e-9; break;
    }
    return v;
}
/* number -> duration: an int counts ticks, a float counts seconds */
Val ev_ticks2dur(Code *c, Ctx *x) { Dur *r = dur_tmp(c, x); Dur t = { (double)c->a->ev(c->a, x).i / TICKS_PER_BEAT, 0 }; *r = t; Val v; v.p = r; return v; }
Val ev_secs2dur(Code *c, Ctx *x)  { Dur *r = dur_tmp(c, x); Dur t = { 0, c->a->ev(c->a, x).f }; *r = t; Val v; v.p = r; return v; }

/* ------------------------------------------------------------------ */
/*  Assignment                                                         */
/* ------------------------------------------------------------------ */

Val ev_assign(Code *c, Ctx *x)
{
    void *m = c->a->ad(c->a, x, NULL);
    Val v = c->b->ev(c->b, x);
    store_val(c->t, m, v);
    return load_val(c->t, m);
}

Val ev_assign_lf(Code *c, Ctx *x) { Val v = c->b->ev(c->b, x); *(double *)(x->fp + c->a->off) = v.f; return v; }
Val ev_assign_li(Code *c, Ctx *x) { Val v = c->b->ev(c->b, x); *(int64_t *)(x->fp + c->a->off) = v.i; return v; }

Val ev_assign_ref(Code *c, Ctx *x)
{
    Val v = c->b->ev(c->b, x);
    if (!c->b->owned) obj_retain(v.p);
    Obj **m = c->a->ad(c->a, x, NULL);
    Obj *old = *m;
    *m = v.p;
    obj_release(old);
    return v;
}

Val ev_assign_agg(Code *c, Ctx *x)
{
    Val v = c->b->ev(c->b, x);
    void *m = c->a->ad(c->a, x, NULL);
    if (v.p == m) return v;
    Type *t = c->t;
    if (t->has_refs) {
        /* keep the old value until the new one is retained (a = a.next) */
        unsigned char tmp[t->size];
        memcpy(tmp, m, (size_t)t->size);
        memmove(m, v.p, (size_t)t->size);
        if (!c->b->owned) val_retain(t, m);
        val_release(t, tmp);
    } else {
        memmove(m, v.p, (size_t)t->size);
    }
    Val r; r.p = m; return r;
}

/* a op= b, and ++/--: the place is computed once */
Val ev_opassign(Code *c, Ctx *x)
{
    void *m = c->a->ad(c->a, x, NULL);
    Val old = load_val(c->t, m);
    Val b = c->b->ev(c->b, x);
    Val r = arith(x, c->op, (TypeKind)c->off2, old, b);
    /* the operation ran in the wider type (off2); store narrows */
    if ((TypeKind)c->off2 == T_FLOAT && !type_is_float(c->t)) {
        Val t; t.i = wrap_int(c->t->k, (int64_t)r.f); r = t;
    } else if ((TypeKind)c->off2 != T_FLOAT && type_is_float(c->t)) {
        Val t; t.f = (double)r.i; r = t;
    }
    store_val(c->t, m, r);
    return load_val(c->t, m);
}

Val ev_incdec(Code *c, Ctx *x)
{
    void *m = c->a->ad(c->a, x, NULL);
    Val old = load_val(c->t, m), nw;
    if (type_is_float(c->t)) nw.f = old.f + (double)c->k.i;
    else nw.i = wrap_int(c->t->k, old.i + c->k.i);
    store_val(c->t, m, nw);
    return c->op ? old : load_val(c->t, m);    /* op = 1: postfix */
}

Val ev_dur_opassign(Code *c, Ctx *x)
{
    Dur *m = c->a->ad(c->a, x, NULL);
    if (c->op == '+' || c->op == '-') {
        Dur *b = c->b->ev(c->b, x).p;
        double s = c->op == '-' ? -1 : 1;
        m->beats += s * b->beats;
        m->secs += s * b->secs;
    } else {
        double k = c->b->ev(c->b, x).f;
        if (c->op == '/') { if (k == 0) rt_error(x, "division by zero"); k = 1 / k; }
        m->beats *= k;
        m->secs *= k;
    }
    Val v; v.p = m; return v;
}

/* make a borrowed ref/aggregate owned (retain it) */
Val ev_retain(Code *c, Ctx *x)
{
    Val v = c->a->ev(c->a, x);
    if (type_is_ref(c->t)) obj_retain(v.p);
    else {
        void *m = x->fp + c->off;                /* copy into a temp, retained */
        memcpy(m, v.p, (size_t)c->t->size);
        val_retain(c->t, m);
        v.p = m;
    }
    return v;
}

Ptr pv_retain(Code *c, Ctx *x) { Ptr q = c->a->pv(c->a, x); obj_retain(q.owner); return q; }

/* member of an owned temp (f().x): copy the field out, then let go of the temp */
Val ev_tmember(Code *c, Ctx *x)
{
    Val v = c->a->ev(c->a, x);
    unsigned char *field = (unsigned char *)v.p + c->off;
    Val r;
    if (type_is_scalar(c->t)) {
        r = load_val(c->t, field);
        if (type_is_ref(c->t)) obj_retain(r.p);
    } else {
        void *m = x->fp + c->off2;
        memcpy(m, field, (size_t)c->t->size);
        val_retain(c->t, m);
        r.p = m;
    }
    val_release(c->a->t, v.p);
    return r;
}

/* Evaluate and let go of whatever the result holds. */
void discard(Ctx *x, Code *e)
{
    if (!e->t || e->t->k == T_VOID) { e->ev(e, x); return; }
    if (e->t->k == T_PTR) {
        Ptr q = e->pv(e, x);
        if (e->owned) obj_release(q.owner);
        return;
    }
    Val v = e->ev(e, x);
    if (!e->owned) return;
    if (type_is_ref(e->t)) obj_release(v.p);
    else if (!type_is_scalar(e->t)) val_release(e->t, v.p);
}

/* ------------------------------------------------------------------ */
/*  Aggregate building: initialiser lists, compound literals           */
/* ------------------------------------------------------------------ */

/* c->off: temp offset; c->list: items, each with off = byte offset in the
 * aggregate and t = the item's type */
Val ev_build(Code *c, Ctx *x)
{
    unsigned char *m = x->fp + c->off;
    memset(m, 0, (size_t)c->t->size);
    for (int i = 0; i < c->n; i++) {
        Code *it = c->list[i];
        init_from(x, it, it->t, m + it->off2);
    }
    Val v; v.p = m; return v;
}

Val ev_strinit(Code *c, Ctx *x)        /* char a[] = "text" */
{
    unsigned char *m = x->fp + c->off;
    memset(m, 0, (size_t)c->t->size);
    size_t n = (size_t)c->k.i;
    if (n > (size_t)c->t->size) n = (size_t)c->t->size;
    memcpy(m, c->p, n);
    Val v; v.p = m; return v;
}

/* ------------------------------------------------------------------ */
/*  Calls                                                              */
/* ------------------------------------------------------------------ */

static void release_locals(Func *f, unsigned char *fp)
{
    for (int i = 0; i < f->n_ref; i++) {
        Type *t = f->ref_locals[i];
        unsigned char *m = fp + f->ref_offs[i];
        if (!t) { obj_release(*(Obj **)m); *(Obj **)m = NULL; }   /* a box */
        else val_release(t, m);
    }
}

void cm7_release_locals(Func *f, unsigned char *fp) { release_locals(f, fp); }

/* run f's body in a frame whose parameters are already filled in */
static void run_body(Ctx *x, Func *f, unsigned char *nf, unsigned char *retp)
{
    unsigned char *saved_fp = x->fp, *saved_retp = x->retp;
    int saved_line = x->line;
    if (++x->depth > 20000) { x->depth = 0; rt_error(x, "too many calls inside each other (endless recursion?)"); }
    x->fp = nf;
    x->retp = retp;
    f->body->ex(f->body, x);
    release_locals(f, nf);
    x->depth--;
    x->fp = saved_fp;
    x->retp = saved_retp;
    x->line = saved_line;
}

static unsigned char *new_frame(Ctx *x, Func *f, size_t *saved_sp)
{
    size_t base = (x->sp + 15) & ~(size_t)15;
    if (base + (size_t)f->frame + 64 > x->size) rt_error(x, "too many calls inside each other (endless recursion?)");
    *saved_sp = x->sp;
    unsigned char *nf = x->stack + base;
    /* only slots that hold references must start empty: everything else
     * is set by its declaration (which zeroes it when it has no value) */
    for (int i = 0; i < f->n_ref; i++) {
        Type *t = f->ref_locals[i];
        memset(nf + f->ref_offs[i], 0, t ? (size_t)t->size : sizeof(void *));
    }
    x->sp = base + (size_t)f->frame;
    return nf;
}

/* c->p: Func; c->list: argument codes (already converted to the parameter
 * types, defaults filled in); c->off: aggregate result temp */
Val ev_call(Code *c, Ctx *x)
{
    Func *f = c->p;
    if (!f->body) rt_error(x, "%s() has no body", f->name);
    size_t saved_sp;
    unsigned char *nf = new_frame(x, f, &saved_sp);
    for (int i = 0; i < c->n; i++) init_from(x, c->list[i], f->sig->params[i], nf + f->poff[i]);
    Type *rt = f->sig->ret;
    unsigned char *retp = (!type_is_scalar(rt) && rt->k != T_VOID && rt->k != T_PTR) ? x->fp + c->off : NULL;
    int line = x->line;
    run_body(x, f, nf, retp);
    x->line = line;
    x->sp = saved_sp;
    if (retp) { Val v; v.p = retp; return v; }
    return x->ret;
}

Ptr pv_call(Code *c, Ctx *x)
{
    Func *f = c->p;
    size_t saved_sp;
    unsigned char *nf = new_frame(x, f, &saved_sp);
    for (int i = 0; i < c->n; i++) init_from(x, c->list[i], f->sig->params[i], nf + f->poff[i]);
    Ptr q;
    unsigned char *retp = (unsigned char *)&q;
    memset(&q, 0, sizeof q);
    run_body(x, f, nf, retp);
    x->sp = saved_sp;
    return q;
}

/* call through a function value: f in c->a */
Val ev_fcall(Code *c, Ctx *x)
{
    Func *f = c->a->ev(c->a, x).p;
    if (!f) rt_error(x, "calling an empty function value");
    if (f->native) {
        Val out;
        native_call(x, f, c->list, c->n, &out, x->fp + c->off);
        return out;
    }
    Code tmp = *c;
    tmp.p = f;
    return ev_call(&tmp, x);
}

Val ev_ncall(Code *c, Ctx *x)
{
    Val out;
    out.i = 0;
    native_call(x, c->p, c->list, c->n, &out, x->fp + c->off);
    return out;
}

/* Call from C (or from the API): args as Vals (aggregates: addresses). */
Val call_func(Ctx *x, Func *f, Val *args, unsigned char *ret_mem)
{
    size_t saved_sp;
    unsigned char *nf = new_frame(x, f, &saved_sp);
    for (int i = 0; i < f->sig->n; i++) {
        Type *t = f->sig->params[i];
        store_val(t, nf + f->poff[i], args[i]);
        val_retain(t, nf + f->poff[i]);
        if (type_is_ref(t)) obj_retain(args[i].p);
    }
    Type *rt = f->sig->ret;
    unsigned char *retp = (!type_is_scalar(rt) && rt->k != T_VOID) ? ret_mem : NULL;
    x->ret.i = 0;
    run_body(x, f, nf, retp);
    x->sp = saved_sp;
    if (retp) { Val v; v.p = retp; return v; }
    return x->ret;
}

/* ------------------------------------------------------------------ */
/*  Statements                                                         */
/* ------------------------------------------------------------------ */

int ex_expr(Code *c, Ctx *x)
{
    x->line = c->line;
    discard(x, c->a);
    if (c->p2) ((void (*)(Code *, Ctx *))c->p2)(c, x);    /* //show */
    return EX_NEXT;
}

int ex_block(Code *c, Ctx *x)
{
    for (int i = 0; i < c->n; i++) {
        int r = c->list[i]->ex(c->list[i], x);
        if (r != EX_NEXT) return r;
    }
    return EX_NEXT;
}

int ex_if(Code *c, Ctx *x)
{
    x->line = c->line;
    if (c->a->ev(c->a, x).i) return c->b->ex(c->b, x);
    if (c->c) return c->c->ex(c->c, x);
    return EX_NEXT;
}

int ex_while(Code *c, Ctx *x)
{
    for (;;) {
        x->line = c->line;
        if (!c->a->ev(c->a, x).i) return EX_NEXT;
        int r = c->b->ex(c->b, x);
        if (r == EX_BREAK) return EX_NEXT;
        if (r == EX_RETURN) return r;
    }
}

int ex_do(Code *c, Ctx *x)
{
    for (;;) {
        int r = c->b->ex(c->b, x);
        if (r == EX_BREAK) return EX_NEXT;
        if (r == EX_RETURN) return r;
        x->line = c->line;
        if (!c->a->ev(c->a, x).i) return EX_NEXT;
    }
}

int ex_for(Code *c, Ctx *x)
{
    if (c->a) { int r = c->a->ex(c->a, x); if (r != EX_NEXT) return r; }
    for (;;) {
        x->line = c->line;
        if (c->b && !c->b->ev(c->b, x).i) return EX_NEXT;
        int r = c->d->ex(c->d, x);
        if (r == EX_BREAK) return EX_NEXT;
        if (r == EX_RETURN) return r;
        if (c->c) discard(x, c->c);
    }
}

int ex_repeat(Code *c, Ctx *x)
{
    x->line = c->line;
    int64_t n = c->a->ev(c->a, x).i;
    for (int64_t i = 0; i < n; i++) {
        int r = c->b->ex(c->b, x);
        if (r == EX_BREAK) return EX_NEXT;
        if (r == EX_RETURN) return r;
    }
    return EX_NEXT;
}

int ex_break(Code *c, Ctx *x)    { (void)c; (void)x; return EX_BREAK; }
int ex_continue(Code *c, Ctx *x) { (void)c; (void)x; return EX_CONTINUE; }

int ex_return(Code *c, Ctx *x)
{
    x->line = c->line;
    if (!c->a) return EX_RETURN;
    Type *t = c->a->t;
    if (t->k == T_PTR) {
        Ptr q = c->a->pv(c->a, x);
        if (!c->a->owned) obj_retain(q.owner);
        *(Ptr *)x->retp = q;
    } else if (type_is_scalar(t)) {
        x->ret = c->a->ev(c->a, x);
        if (type_is_ref(t) && !c->a->owned) obj_retain(x->ret.p);
    } else {
        init_from(x, c->a, t, x->retp);
    }
    return EX_RETURN;
}

/* switch: c->a value, c->list the body's statements, c->p an int64 table of
 * case values, c->p2 an int table of statement indexes, c->n2 cases in off,
 * default index in off2 (-1: none) */
int ex_switch(Code *c, Ctx *x)
{
    x->line = c->line;
    int64_t v = c->a->ev(c->a, x).i;
    const int64_t *vals = c->p;
    const int *at = c->p2;
    int start = (int)c->off2;
    for (int i = 0; i < (int)c->off; i++) if (vals[i] == v) { start = at[i]; break; }
    if (start < 0) return EX_NEXT;
    for (int i = start; i < c->n; i++) {
        int r = c->list[i]->ex(c->list[i], x);
        if (r == EX_BREAK) return EX_NEXT;
        if (r != EX_NEXT) return r;
    }
    return EX_NEXT;
}

/* declaration with a value: c->a = initial value code, c->off = where,
 * c->t = type; c->op: 1 = boxed (slot holds a box) */
int ex_decl(Code *c, Ctx *x)
{
    x->line = c->line;
    unsigned char *m;
    if (c->op == 1) {
        Obj **slot = (Obj **)(x->fp + c->off);
        obj_release(*slot);
        *slot = obj_new(OBJ_BOX, (size_t)c->t->size, c->t);
        m = (*slot)->data;
    } else {
        m = x->fp + c->off;
        val_release(c->t, m);              /* a loop declaring it again */
        memset(m, 0, (size_t)c->t->size);
    }
    if (c->a) init_from(x, c->a, c->t, m);
    if (c->p2) ((void (*)(Code *, Ctx *))c->p2)(c, x);
    return EX_NEXT;
}

/* keep locals: c->off2 = frame slot holding the per-note base (the next
 * slot says whether this is the note's first sample); c->off = bytes */
int ex_keep_enter(Code *c, Ctx *x)
{
    unsigned char **slot = (unsigned char **)(x->fp + c->off2);
    int64_t *fresh = (int64_t *)(x->fp + c->off2 + 8);
    if (!x->voice) { *slot = NULL; *fresh = 0; return EX_NEXT; }
    float *mem = voice_memory_for(x, (int)((c->off + 3) / 4) + 1);
    *slot = (unsigned char *)(mem + 1);
    *fresh = mem[0] == 0;
    mem[0] = 1;
    return EX_NEXT;
}

/* keep T x = init;  runs init on the note's first sample only */
int ex_keep_decl(Code *c, Ctx *x)
{
    x->line = c->line;
    unsigned char *base = *(unsigned char **)(x->fp + c->off2);
    if (!base) rt_error(x, "'keep' variables only keep their value inside a voice");
    if (*(int64_t *)(x->fp + c->off2 + 8) && c->a) init_from(x, c->a, c->t, base + c->off);
    return EX_NEXT;
}

bool run_globals(Program *p, Ctx *x)
{
    jmp_buf trap;
    jmp_buf *saved = x->trap;
    x->trap = &trap;
    x->failed = false;
    if (setjmp(trap)) { x->trap = saved; return false; }
    call_func(x, p->funcs[0], NULL, NULL);
    x->trap = saved;
    return true;
}

/* ------------------------------------------------------------------ */
/*  Bits check.c needs                                                 */
/* ------------------------------------------------------------------ */

Val ev_agg_addr(Code *c, Ctx *x) { Val v; v.p = c->ad(c, x, NULL); return v; }

/* global initialiser: c->p = address */
int ex_ginit(Code *c, Ctx *x)
{
    x->line = c->line;
    if (c->a) init_from(x, c->a, c->t, c->p);
    return EX_NEXT;
}

/* a parameter whose address is taken: move it from its slot into a box */
int ex_box_param(Code *c, Ctx *x)
{
    Obj *b = obj_new(OBJ_BOX, (size_t)c->t->size, c->t);
    memcpy(b->data, x->fp + c->off, (size_t)c->t->size);   /* moves its refs too */
    memset(x->fp + c->off, 0, (size_t)c->t->size);
    *(Obj **)(x->fp + c->off2) = b;
    return EX_NEXT;
}

int ex_nop(Code *c, Ctx *x) { (void)c; (void)x; return EX_NEXT; }

/* string[i]: one character, read only */
Val ev_strindex(Code *c, Ctx *x)
{
    Obj *o = c->a->ev(c->a, x).p;
    int64_t i = c->b->ev(c->b, x).i;
    size_t n = o ? strlen((const char *)o->data) : 0;
    if (i < 0 || (size_t)i > n) {
        if (c->a->owned) obj_release(o);
        rt_error(x, "character %lld is outside the string (0 .. %zu)", (long long)i, n);
    }
    Val v;
    v.i = o ? (int8_t)o->data[i] : 0;
    if (c->a->owned) obj_release(o);
    return v;
}

/* the child's value as is, under another type (float32 read as float, widening ints) */
Val ev_pass(Code *c, Ctx *x) { return c->a->ev(c->a, x); }

/* a pointer stored in a place reached through its own address function */
Ptr pv_load_self(Code *c, Ctx *x) { return *(Ptr *)c->ad(c, x, NULL); }
Ptr pv_pass(Code *c, Ctx *x) { return c->a->pv(c->a, x); }

/* plain number locals: declarations, +=, return */
int ex_decl_f(Code *c, Ctx *x) { *(double *)(x->fp + c->off) = c->a ? c->a->ev(c->a, x).f : 0.0; return EX_NEXT; }
int ex_decl_i(Code *c, Ctx *x) { *(int64_t *)(x->fp + c->off) = c->a ? c->a->ev(c->a, x).i : 0; return EX_NEXT; }
int ex_decl_scalar(Code *c, Ctx *x)
{
    Val v;
    if (c->a) v = c->a->ev(c->a, x); else v.i = 0;
    store_val(c->t, x->fp + c->off, v);
    return EX_NEXT;
}
Val ev_addassign_lf(Code *c, Ctx *x)
{
    double *m = (double *)(x->fp + c->a->off);
    double b = c->b->ev(c->b, x).f;
    Val v;
    switch (c->op) {
    case '+': v.f = *m += b; break;
    case '-': v.f = *m -= b; break;
    case '*': v.f = *m *= b; break;
    default:  v.f = *m /= b; break;
    }
    return v;
}
int ex_return_scalar(Code *c, Ctx *x) { x->line = c->line; x->ret = c->a->ev(c->a, x); return EX_RETURN; }

/* ------------------------------------------------------------------ */
/*  Fast paths (check.c picks them when the shapes fit)                */
/* ------------------------------------------------------------------ */

/* float32 read straight from its place, as a float */
Val ev_load_f32_self(Code *c, Ctx *x) { Val v; v.f = *(float *)c->ad(c, x, NULL); return v; }

/* fused float arithmetic: L = local, K = constant, X = anything */
#define LOC(c) (*(double *)(x->fp + (c)->off))
#define FUSED(NAME, OP)                                                                              \
    Val ev_##NAME##_lk(Code *c, Ctx *x) { Val v; v.f = LOC(c->a) OP c->b->k.f; return v; }           \
    Val ev_##NAME##_kl(Code *c, Ctx *x) { Val v; v.f = c->a->k.f OP LOC(c->b); return v; }           \
    Val ev_##NAME##_ll(Code *c, Ctx *x) { Val v; v.f = LOC(c->a) OP LOC(c->b); return v; }           \
    Val ev_##NAME##_xk(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f OP c->b->k.f; return v; } \
    Val ev_##NAME##_kx(Code *c, Ctx *x) { Val v; v.f = c->a->k.f OP c->b->ev(c->b, x).f; return v; } \
    Val ev_##NAME##_lx(Code *c, Ctx *x) { Val v; v.f = LOC(c->a) OP c->b->ev(c->b, x).f; return v; } \
    Val ev_##NAME##_xl(Code *c, Ctx *x) { Val v; v.f = c->a->ev(c->a, x).f OP LOC(c->b); return v; }
FUSED(addf, +)
FUSED(subf, -)
FUSED(mulf, *)
FUSED(divf, /)

/* comparisons, one function per operator and kind */
#define CMPS(NAME, OP)                                                                              \
    Val ev_##NAME##_f(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).f OP c->b->ev(c->b, x).f; return v; } \
    Val ev_##NAME##_i(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).i OP c->b->ev(c->b, x).i; return v; } \
    Val ev_##NAME##_fk(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).f OP c->b->k.f; return v; }        \
    Val ev_##NAME##_ik(Code *c, Ctx *x) { Val v; v.i = c->a->ev(c->a, x).i OP c->b->k.i; return v; }
CMPS(lt, <)
CMPS(gt, >)
CMPS(le, <=)
CMPS(ge, >=)
CMPS(eq, ==)
CMPS(ne, !=)

/* statements whose value holds nothing to let go of */
int ex_expr_plain(Code *c, Ctx *x)
{
    x->line = c->line;
    c->a->ev(c->a, x);
    return EX_NEXT;
}

/* i++ / ++i / i-- on an int local */
Val ev_inc_li(Code *c, Ctx *x)
{
    int64_t *m = (int64_t *)(x->fp + c->a->off);
    Val v;
    int64_t old = *m;
    *m = (int64_t)((uint64_t)old + (uint64_t)c->k.i);
    v.i = c->op ? old : *m;
    return v;
}

Val ev_addassign_li(Code *c, Ctx *x)
{
    int64_t *m = (int64_t *)(x->fp + c->a->off);
    int64_t b = c->b->ev(c->b, x).i;
    Val v;
    v.i = *m = (int64_t)(c->op == '+' ? (uint64_t)*m + (uint64_t)b : (uint64_t)*m - (uint64_t)b);
    return v;
}

/* calls to functions that take and give only numbers and hold no
 * references: no frame clearing, no cleanup, arguments stored directly */
Val ev_call_simple(Code *c, Ctx *x)
{
    Func *f = c->p;
    if (!f->simple) return ev_call(c, x);
    size_t base = (x->sp + 15) & ~(size_t)15;
    if (base + (size_t)f->frame + 64 > x->size) rt_error(x, "too many calls inside each other (endless recursion?)");
    unsigned char *nf = x->stack + base;
    size_t saved_sp = x->sp;
    x->sp = base + (size_t)f->frame;          /* reserve it first: arguments may call functions too */
    for (int i = 0; i < c->n; i++) {
        Code *a = c->list[i];
        unsigned char *m = nf + f->poff[i];
        switch (f->pkind[i]) {
        case 0: *(int64_t *)m = a->ev(a, x).i; break;      /* ints, voices, handles */
        case 1: *(double *)m = a->ev(a, x).f; break;
        case 3: memcpy(m, a->ev(a, x).p, (size_t)f->sig->params[i]->size); break;   /* plain struct */
        default: store_val(f->sig->params[i], m, a->ev(a, x)); break;
        }
    }
    unsigned char *saved_fp = x->fp;
    int saved_line = x->line;
    if (++x->depth > 20000) { x->depth = 0; rt_error(x, "too many calls inside each other (endless recursion?)"); }
    x->fp = nf;
    f->body->ex(f->body, x);
    x->depth--;
    x->fp = saved_fp;
    x->line = saved_line;
    x->sp = saved_sp;
    return x->ret;
}

/* v->hz with v a local voice: one step */
Val ev_vf32_l(Code *c, Ctx *x)
{
    unsigned char *v = *(unsigned char **)(x->fp + c->a->off);
    if (!v) rt_error(x, "this voice isn't playing (voice used outside a voice function?)");
    Val r;
    r.f = *(float *)(v + c->off);
    return r;
}

/* 32-bit unsigned arithmetic (hashes, bit tricks): wraps like C */
#define U32OP(NAME, EXPR)                                                                            \
    Val ev_u32_##NAME(Code *c, Ctx *x)                                                               \
    { uint32_t a = (uint32_t)c->a->ev(c->a, x).i, b = (uint32_t)c->b->ev(c->b, x).i; Val v; v.i = (uint32_t)(EXPR); return v; }
U32OP(add, a + b)
U32OP(sub, a - b)
U32OP(mul, a * b)
U32OP(xor, a ^ b)
U32OP(and, a & b)
U32OP(or, a | b)
Val ev_u32_shl(Code *c, Ctx *x) { uint32_t a = (uint32_t)c->a->ev(c->a, x).i; int64_t b = c->b->ev(c->b, x).i; Val v; v.i = (b < 0 || b > 63) ? 0 : (uint32_t)((uint64_t)a << b); return v; }
Val ev_u32_shr(Code *c, Ctx *x) { uint32_t a = (uint32_t)c->a->ev(c->a, x).i; int64_t b = c->b->ev(c->b, x).i; Val v; v.i = (b < 0 || b > 63) ? 0 : (uint32_t)(a >> b); return v; }

/* x op= y on a uint32_t local */
Val ev_opassign_lu32(Code *c, Ctx *x)
{
    uint32_t *m = (uint32_t *)(x->fp + c->a->off);
    int64_t bi = c->b->ev(c->b, x).i;
    uint32_t b = (uint32_t)bi;
    switch (c->op) {
    case '+': *m += b; break;
    case '-': *m -= b; break;
    case '*': *m *= b; break;
    case '^': *m ^= b; break;
    case '&': *m &= b; break;
    case '|': *m |= b; break;
    case P_SHL: *m = (bi < 0 || bi > 31) ? 0 : *m << bi; break;
    case P_SHR: *m = (bi < 0 || bi > 31) ? 0 : *m >> bi; break;
    default: return ev_opassign(c, x);
    }
    Val v;
    v.i = *m;
    return v;
}

/* a[i] on a local or global array: no chain of address calls */
void *ad_lindex(Code *c, Ctx *x, Ptr *out)
{
    int64_t i = c->b->ev(c->b, x).i;
    int64_t len = c->k.i;
    if (i < 0 || i >= len) rt_error(x, "index %lld is outside the array (0 .. %lld)", (long long)i, (long long)len - 1);
    if (out) { out->owner = NULL; out->lo = (int32_t)i; out->hi = (int32_t)(len - 1 - i); }
    return x->fp + c->off2 + i * c->off;
}

void *ad_gindex(Code *c, Ctx *x, Ptr *out)
{
    int64_t i = c->b->ev(c->b, x).i;
    int64_t len = c->k.i;
    if (i < 0 || i >= len) rt_error(x, "index %lld is outside the array (0 .. %lld)", (long long)i, (long long)len - 1);
    if (out) { out->owner = NULL; out->lo = (int32_t)i; out->hi = (int32_t)(len - 1 - i); }
    return (unsigned char *)c->p + i * c->off;
}
