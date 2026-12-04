/*
 * voices.c — Cm7 voices inside the sound graph.
 *
 * A voice function runs while its sound renders, which with streaming is
 * later than the synth() call that made it, maybe on another thread, maybe
 * while the song's code runs on. So a voice gets, when synth() is made:
 *   - a copy of the mutable globals it may touch (found by reading its
 *     code and everything it calls), swapped in while it renders: it sees
 *     the song as it was at synth(), and what it writes stays its own;
 *   - the tempo then (durations inside the voice);
 *   - its own random numbers, split off the song's.
 * That makes a voice's sound depend only on its recipe: the same whether
 * it plays live or is written to a file, whenever it renders.
 */
#define _GNU_SOURCE
#include "run.h"
#include "../stream.h"
#include "cm7.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* defined in prelude.c */
int32_t  cm7_rand(void);
void     cm7_srand(uint32_t seed);
uint32_t cm7_rand_split(void);
extern __thread uint32_t *cm7_rand_cur;
/* native.c: the trampolines the engine calls for Cm7 voices */
float  cm7_voice_mono(voice_state *v);
stereo cm7_voice_stereo(voice_state *v);

/* Song code and voices with a copy of the globals swapped in never overlap. */
static pthread_mutex_t glock;
static pthread_once_t glock_once = PTHREAD_ONCE_INIT;
static void glock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&glock, &a);
    pthread_mutexattr_destroy(&a);
}
static __thread int glock_depth;
void cm7_globals_lock(void) { pthread_once(&glock_once, glock_init); pthread_mutex_lock(&glock); glock_depth++; }
void cm7_globals_unlock(void) { glock_depth--; pthread_mutex_unlock(&glock); }

/* Song code waiting for a render (sound_peak, reading samples ...) lets go
 * of the globals while it waits: it isn't running, so voices may swap
 * their copies in on any thread, and the render uses every core. */
static int yield(void)
{
    int d = glock_depth;
    for (int i = 0; i < d; i++) cm7_globals_unlock();
    return d;
}
static void resume(int d) { for (int i = 0; i < d; i++) cm7_globals_lock(); }

/* ---- which globals a voice may touch -------------------------------- */

typedef struct { const void **v; uint32_t cap, n; } pset;

static bool pset_add(pset *s, const void *p)     /* true: newly added */
{
    if (s->n * 2 + 2 > s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 256;
        const void **v = calloc(cap, sizeof *v);
        if (!v) return false;
        for (uint32_t i = 0; i < s->cap; i++) {
            if (!s->v[i]) continue;
            uint32_t j = (uint32_t)(((uintptr_t)s->v[i] >> 4) * 2654435761u) & (cap - 1);
            while (v[j]) j = (j + 1) & (cap - 1);
            v[j] = s->v[i];
        }
        free(s->v);
        s->v = v;
        s->cap = cap;
    }
    uint32_t j = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (s->cap - 1);
    while (s->v[j]) { if (s->v[j] == p) return false; j = (j + 1) & (s->cap - 1); }
    s->v[j] = p;
    s->n++;
    return true;
}

static bool pset_has(const pset *s, const void *p)
{
    if (!s->cap) return false;
    uint32_t j = (uint32_t)(((uintptr_t)p >> 4) * 2654435761u) & (s->cap - 1);
    while (s->v[j]) { if (s->v[j] == p) return true; j = (j + 1) & (s->cap - 1); }
    return false;
}

typedef struct {
    Program *p;
    pset     seen;          /* Code nodes and functions already read */
    pset     funcs;         /* the program's functions */
    bool    *touched;       /* by global index */
    bool    *written;       /* ... and may change it (assigned, ++, its address taken) */
    bool     all, rand;
} scan;

static int global_at(Program *p, const void *addr)
{
    for (int i = 0; i < p->nglob; i++) {
        const unsigned char *g = p->gaddr[i];
        size_t size = (size_t)(p->gtype[i]->size ? p->gtype[i]->size : 1);
        if ((const unsigned char *)addr >= g && (const unsigned char *)addr < g + size) return i;
    }
    return -1;
}

static void scan_func(scan *s, Func *f);

/* The global a place (the left of =, the operand of &) lies in, if any:
 * down through fields and elements to where the place starts. */
static void place_written(scan *s, Code *k)
{
    for (; k && k->ad; k = k->a)
        if (k->ad == ad_global || k->ad == ad_gindex) {
            int g = global_at(s->p, k->p);
            if (g >= 0) s->written[g] = true;
            return;
        }
}

static bool writes(const Code *c)
{
    return c->ev == ev_assign || c->ev == ev_assign_lf || c->ev == ev_assign_li || c->ev == ev_assign_ref
        || c->ev == ev_assign_agg || c->ev == ev_opassign || c->ev == ev_opassign_lu32 || c->ev == ev_incdec
        || c->ev == ev_inc_li || c->ev == ev_addassign_lf || c->ev == ev_addassign_li || c->ev == ev_dur_opassign
        || c->pv == pv_assign;
}

static void scan_code(scan *s, Code *c)
{
    if (!c || !pset_add(&s->seen, c)) return;
    if (c->ev == ev_fcall) { s->all = true; s->rand = true; }   /* calls a function value: anything */
    if (writes(c)) place_written(s, c->a);
    /* a pointer to it (&g, an array passed on) can write it from anywhere */
    if (c->pv == pv_addr || c->pv == pv_decay) place_written(s, c->a);
    if (c->p) {
        int g = global_at(s->p, c->p);
        if (g >= 0) s->touched[g] = true;
        else if (pset_has(&s->funcs, c->p)) scan_func(s, c->p);
    }
    scan_code(s, c->a); scan_code(s, c->b); scan_code(s, c->c); scan_code(s, c->d);
    for (int i = 0; i < c->n; i++) if (c->list) scan_code(s, c->list[i]);
}

static void scan_func(scan *s, Func *f)
{
    if (!f || !pset_add(&s->seen, f)) return;
    if (f->native) {
        if (f->native->fn == (void *)cm7_rand || f->native->fn == (void *)cm7_srand) s->rand = true;
        return;
    }
    scan_code(s, f->body);
}

static bool type_has_ptr(const Type *t)
{
    t = type_unconst((Type *)t);
    if (t->k == T_PTR || t->k == T_FUNC) return true;
    if (t->k == T_ARRAY) return type_has_ptr(t->base);
    if (t->k == T_STRUCT) for (int i = 0; i < t->nfields; i++) if (type_has_ptr(t->fields[i].t)) return true;
    return false;
}

static bool mutable_global(Program *p, int i) { return !p->gtype[i]->is_const; }

static void analyse(Func *f)
{
    if (f->vg_state == 2) return;
    Program *p = f->prog;
    scan s = { .p = p };
    s.touched = calloc((size_t)(p->nglob ? p->nglob : 1), sizeof *s.touched);
    s.written = calloc((size_t)(p->nglob ? p->nglob : 1), sizeof *s.written);
    if (!s.written) { free(s.touched); s.touched = NULL; }
    for (int i = 0; i < p->nfuncs; i++) pset_add(&s.funcs, p->funcs[i]);
    if (s.touched) scan_func(&s, f);
    else s.all = true;
    /* a pointer read from a global may lead to any global */
    for (int i = 0; i < p->nglob && !s.all; i++)
        if (s.touched[i] && type_has_ptr(p->gtype[i])) s.all = true;
    int n = 0;
    for (int i = 0; i < p->nglob; i++) if (mutable_global(p, i) && (s.all || s.touched[i])) n++;
    f->vg_idx = n ? malloc((size_t)n * sizeof *f->vg_idx) : NULL;
    f->vg_n = 0;
    for (int i = 0; i < p->nglob && f->vg_idx; i++)
        if (mutable_global(p, i) && (s.all || s.touched[i])) f->vg_idx[f->vg_n++] = i;
    f->vg_rand = s.rand;
    /* read-only: nothing it does can change them, and reading them doesn't
     * either (no reference counts, which every reader would bump) */
    f->vg_ro = f->vg_n > 0 && !s.all && !s.rand;
    for (int i = 0; i < f->vg_n && f->vg_ro; i++)
        if (s.written[f->vg_idx[i]] || p->gtype[f->vg_idx[i]]->has_refs) f->vg_ro = false;
    f->vg_state = 2;
    free(s.touched);
    free(s.written);
    free(s.seen.v);
    free(s.funcs.v);
}

/* ---- what a voice keeps, and putting it in place --------------------- */

typedef struct {
    Program *p;
    int      n;
    int     *idx;           /* globals */
    size_t  *off;           /* where each sits in bytes */
    unsigned char *bytes;   /* their values at synth() */
    size_t   size;
    double   bpm;
    bool     rand;
    bool     ro;            /* the voice only reads them: shared by notes playing at once */
    uint32_t seed;
} vcap;

static void retain_all(const vcap *k, unsigned char *mem)
{
    for (int i = 0; i < k->n; i++) {
        Type *t = k->p->gtype[k->idx[i]];
        if (t->has_refs) val_retain(t, mem + k->off[i]);
    }
}

static void release_all(const vcap *k, unsigned char *mem)
{
    for (int i = 0; i < k->n; i++) {
        Type *t = k->p->gtype[k->idx[i]];
        if (t->has_refs) val_release(t, mem + k->off[i]);
    }
}

static void *capture(const instrument *ins, shash *h, int *flags)
{
    if (ins->voice != cm7_voice_mono && ins->voice_stereo != cm7_voice_stereo) return NULL;
    Func *f = ins->user;
    if (!f || !f->prog) return NULL;
    cm7_globals_lock();
    analyse(f);
    vcap *k = calloc(1, sizeof *k);
    if (!k) { cm7_globals_unlock(); return NULL; }
    Program *p = f->prog;
    k->p = p;
    k->bpm = audio.bpm;
    shash_u64(h, p->serial);
    shash_f64(h, k->bpm);
    if (f->vg_rand) {
        *flags |= SNF_SERIAL;                        /* one random stream, drawn in note order */
        k->rand = true;
        k->seed = cm7_rand_split();
        shash_u64(h, k->seed);
    }
    if (f->vg_n) {
        k->n = f->vg_n;
        k->idx = f->vg_idx;                          /* the function's: lives as long as the program */
        k->off = malloc((size_t)k->n * sizeof *k->off);
        size_t size = 0;
        for (int i = 0; i < k->n && k->off; i++) {
            size = (size + 15) & ~(size_t)15;
            k->off[i] = size;
            size += (size_t)(p->gtype[k->idx[i]]->size ? p->gtype[k->idx[i]]->size : 1);
        }
        k->size = size;
        k->bytes = k->off ? malloc(size ? size : 1) : NULL;
        if (!k->bytes) { free(k->off); free(k); cm7_globals_unlock(); return NULL; }
        memset(k->bytes, 0, size);
        for (int i = 0; i < k->n; i++) {
            int g = k->idx[i];
            memcpy(k->bytes + k->off[i], p->gaddr[g], (size_t)p->gtype[g]->size);
            shash_u64(h, (uint64_t)g);
            shash_bytes(h, k->bytes + k->off[i], (size_t)p->gtype[g]->size);
        }
        retain_all(k, k->bytes);
        k->ro = f->vg_ro;
        *flags |= SNF_GLOBALS | (k->ro ? 0 : SNF_SERIAL);
    }
    cm7_globals_unlock();
    return k;
}

static void release(void *cap)
{
    vcap *k = cap;
    if (!k) return;
    if (k->bytes) { cm7_globals_lock(); release_all(k, k->bytes); cm7_globals_unlock(); }
    free(k->bytes);
    free(k->off);
    free(k);
}

static void swap(const vcap *k, unsigned char *mine)
{
    unsigned char tmp[256];
    for (int i = 0; i < k->n; i++) {
        unsigned char *live = k->p->gaddr[k->idx[i]], *own = mine + k->off[i];
        size_t size = (size_t)k->p->gtype[k->idx[i]]->size;
        for (size_t o = 0; o < size; o += sizeof tmp) {
            size_t c = size - o < sizeof tmp ? size - o : sizeof tmp;
            if (!memcmp(live + o, own + o, c)) continue;      /* the same bytes: swapping them changes nothing */
            memcpy(tmp, live + o, c);
            memcpy(live + o, own + o, c);
            memcpy(own + o, tmp, c);
        }
    }
}

/* the instance's copy of the globals into place, for as long as it plays */
static void globals_in(sinst *I, const vcap *k)
{
    cm7_globals_lock();
    if (!I->gsnap && (I->gsnap = malloc(k->size ? k->size : 1))) {
        memcpy(I->gsnap, k->bytes, k->size);
        retain_all(k, I->gsnap);
    }
    if (I->gsnap) swap(k, I->gsnap);
}

static void globals_out(sinst *I, const vcap *k)
{
    if (I->gsnap) swap(k, I->gsnap);
    cm7_globals_unlock();
}

static void share_in(sinst *I, void *cap)
{
    vcap *k = cap;
    if (k->n && k->ro) globals_in(I, k);
}

static void share_out(sinst *I, void *cap)
{
    vcap *k = cap;
    if (k->n && k->ro) globals_out(I, k);
}

static void enter(sinst *I, void *cap)
{
    vcap *k = cap;
    audio_voice_bpm = k->bpm;
    if (k->rand) {
        if (!I->rand_state) I->rand_state = k->seed ? k->seed : 1;
        cm7_rand_cur = &I->rand_state;
    }
    if (k->n && !k->ro) globals_in(I, k);
}

static void leave(sinst *I, void *cap)
{
    vcap *k = cap;
    if (k->n && !k->ro) globals_out(I, k);
    cm7_rand_cur = NULL;
    audio_voice_bpm = 0;
    /* a voice that failed on this thread stops the render, with its reason */
    Ctx *x = ctx_current(k->p);
    if (x->failed) {
        sinst_fail(I, x->err[0] ? x->err : "a voice failed");
        x->failed = false;
    }
}

static void inst_done(sinst *I, void *cap)
{
    vcap *k = cap;
    if (k->n && I->gsnap) {
        cm7_globals_lock();
        release_all(k, I->gsnap);
        cm7_globals_unlock();
    }
}

static const voice_hooks hooks = { capture, release, enter, leave, inst_done, yield, resume, share_in, share_out };

void cm7_voices_install(void) { audio_voice_hooks = &hooks; }
