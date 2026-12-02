/*
 * stream.c — the sound graph's core: nodes, hashing, render sessions,
 * instances, and the basic node kinds (buffers, silence, sums, gains).
 * See stream.h for the rules every node kind keeps.
 */
#define _GNU_SOURCE
#include "stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/*  Thread state                                                       */
/* ------------------------------------------------------------------ */

static __thread int lazy_mode;               /* sounds made on this thread stay recipes */
__thread double audio_voice_bpm;
__thread int    audio_in_render;

void audio_lazy(bool on) { lazy_mode = on; }
bool audio_lazy_on(void) { return lazy_mode != 0; }

void hb_init(void);
void fx_tables_init(void);

static pthread_once_t tables_once = PTHREAD_ONCE_INIT;
static void tables_init(void) { hb_init(); fx_tables_init(); }
void dsp_tables_init(void) { pthread_once(&tables_once, tables_init); }

/* ------------------------------------------------------------------ */
/*  Hashing: 128 bits, every byte mixed into both halves               */
/* ------------------------------------------------------------------ */

static inline uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }
static inline uint64_t fmix64(uint64_t k)
{
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}

static void shash_word(shash *h, uint64_t w)
{
    const uint64_t c1 = 0x87c37b91114253d5ULL, c2 = 0x4cf5ad432745937fULL;
    uint64_t k1 = w * c1;
    k1 = rotl64(k1, 31) * c2;
    h->a ^= k1;
    h->a = rotl64(h->a, 27) + h->b;
    h->a = h->a * 5 + 0x52dce729;
    uint64_t k2 = (w ^ h->n) * c2;
    k2 = rotl64(k2, 33) * c1;
    h->b ^= k2;
    h->b = rotl64(h->b, 31) + h->a;
    h->b = h->b * 5 + 0x38495ab5;
    h->n++;
}

void shash_init(shash *h, const char *kind)
{
    h->a = 0x9E3779B97F4A7C15ULL;
    h->b = 0xC2B2AE3D27D4EB4FULL;
    h->n = 0;
    shash_bytes(h, kind, strlen(kind) + 1);
}

void shash_bytes(shash *h, const void *p, size_t n)
{
    const unsigned char *c = p;
    while (n >= 8) { uint64_t w; memcpy(&w, c, 8); shash_word(h, w); c += 8; n -= 8; }
    uint64_t w = 0xA5ULL << 56 | n;            /* the tail, with its length */
    memcpy(&w, c, n);
    shash_word(h, w ^ ((uint64_t)n << 56));
}

void shash_u64(shash *h, uint64_t v) { shash_word(h, v); }
void shash_f32(shash *h, float v) { uint32_t u; memcpy(&u, &v, 4); shash_word(h, u | 0xF32ULL << 40); }
void shash_f64(shash *h, double v) { uint64_t u; memcpy(&u, &v, 8); shash_word(h, u); shash_word(h, 0xF64); }

void shash_done(shash *h, snode *n)
{
    shash_u64(h, n->length);
    shash_u64(h, (uint64_t)n->nkid);
    for (int i = 0; i < n->nkid; i++) {
        shash_u64(h, n->kid[i]->h[0]);
        shash_u64(h, n->kid[i]->h[1]);
        shash_u64(h, (uint64_t)n->kid_off[i]);
    }
    uint64_t a = h->a ^ h->n, b = h->b ^ h->n;
    a += b; b += a;
    a = fmix64(a); b = fmix64(b);
    a += b; b += a;
    n->h[0] = a;
    n->h[1] = b;
}

/* ------------------------------------------------------------------ */
/*  Nodes                                                              */
/* ------------------------------------------------------------------ */

snode *snode_new(const snode_ops *ops, void *par, uint32_t length, int nkid)
{
    snode *n = calloc(1, sizeof *n);
    if (!n) return NULL;
    n->ops = ops;
    atomic_init(&n->rc, 1);
    n->par = par;
    n->length = length;
    n->nkid = nkid;
    if (nkid) {
        n->kid = calloc((size_t)nkid, sizeof *n->kid);
        n->kid_off = calloc((size_t)nkid, sizeof *n->kid_off);
        if (!n->kid || !n->kid_off) { free(n->kid); free(n->kid_off); free(n); return NULL; }
    }
    pthread_mutex_init(&n->mat_lock, NULL);
    return n;
}

snode *snode_ref(snode *n)
{
    if (n) atomic_fetch_add_explicit(&n->rc, 1, memory_order_relaxed);
    return n;
}

void snode_unref(snode *n)
{
    if (!n || atomic_fetch_sub_explicit(&n->rc, 1, memory_order_acq_rel) != 1) return;
    for (int i = 0; i < n->nkid; i++) snode_unref(n->kid[i]);
    free(n->kid);
    free(n->kid_off);
    if (n->ops->drop) n->ops->drop(n);
    free(n->mat_l);
    free(n->mat_r);
    pthread_mutex_destroy(&n->mat_lock);
    free(n);
}

/* ------------------------------------------------------------------ */
/*  Sessions and instances                                             */
/* ------------------------------------------------------------------ */

#define CHUNK 1024                            /* frames per run() call, at most */

typedef struct ssession {
    pthread_mutex_t m;                        /* the instance table */
    sinst  **tab;                             /* open-addressed by node hash */
    int      cap, count;
    sinst  **all;                             /* in creation order, for teardown */
    int      nall, capall;
    atomic_bool failed;
} ssession;

static ssession *session_new(void)
{
    ssession *S = calloc(1, sizeof *S);
    if (!S) return NULL;
    pthread_mutex_init(&S->m, NULL);
    S->cap = 64;
    S->tab = calloc((size_t)S->cap, sizeof *S->tab);
    if (!S->tab) { free(S); return NULL; }
    return S;
}

static void inst_free(sinst *I);

static void session_free(ssession *S)
{
    if (!S) return;
    for (int i = S->nall; i-- > 0;) inst_free(S->all[i]);
    free(S->all);
    free(S->tab);
    pthread_mutex_destroy(&S->m);
    free(S);
}

static bool same_hash(const snode *a, const snode *b) { return a->h[0] == b->h[0] && a->h[1] == b->h[1]; }

static sinst *inst_new(ssession *S, snode *n);

/* The session's instance of a node: one per distinct recipe. */
static sinst *instantiate(ssession *S, snode *n)
{
    pthread_mutex_lock(&S->m);
    uint32_t mask = (uint32_t)S->cap - 1, i = (uint32_t)n->h[0] & mask;
    while (S->tab[i]) {
        if (same_hash(S->tab[i]->n, n)) { sinst *I = S->tab[i]; pthread_mutex_unlock(&S->m); return I; }
        i = (i + 1) & mask;
    }
    pthread_mutex_unlock(&S->m);
    sinst *I = inst_new(S, n);                /* makes the children's instances first */
    if (!I) return NULL;
    pthread_mutex_lock(&S->m);
    if (S->count * 2 + 2 > S->cap) {
        int cap = S->cap * 2;
        sinst **tab = calloc((size_t)cap, sizeof *tab);
        if (tab) {
            for (int k = 0; k < S->cap; k++) {
                sinst *x = S->tab[k];
                if (!x) continue;
                uint32_t j = (uint32_t)x->n->h[0] & (uint32_t)(cap - 1);
                while (tab[j]) j = (j + 1) & (uint32_t)(cap - 1);
                tab[j] = x;
            }
            free(S->tab);
            S->tab = tab;
            S->cap = cap;
        }
    }
    mask = (uint32_t)S->cap - 1;
    i = (uint32_t)n->h[0] & mask;
    while (S->tab[i]) {
        if (same_hash(S->tab[i]->n, n)) {        /* made meanwhile by another thread */
            sinst *other = S->tab[i];
            pthread_mutex_unlock(&S->m);
            return other;                        /* (ours stays in `all`, unused) */
        }
        i = (i + 1) & mask;
    }
    S->tab[i] = I;
    S->count++;
    pthread_mutex_unlock(&S->m);
    return I;
}

static void add_reader(sinst *C, sedge *e)
{
    pthread_mutex_lock(&C->m);
    if (C->nreaders % 8 == 0) {
        sedge **r = realloc(C->readers, (size_t)(C->nreaders + 8) * sizeof *r);
        if (r) C->readers = r;
    }
    if (C->readers) C->readers[C->nreaders++] = e;
    pthread_mutex_unlock(&C->m);
}

static sinst *inst_new(ssession *S, snode *n)
{
    sinst *I = calloc(1, sizeof *I);
    if (!I) return NULL;
    I->n = n;
    I->S = S;
    I->end = -1;
    pthread_mutex_init(&I->m, NULL);
    pthread_cond_init(&I->cv, NULL);
    pthread_mutex_lock(&S->m);
    if (S->nall == S->capall) {
        int cap = S->capall ? S->capall * 2 : 64;
        sinst **a = realloc(S->all, (size_t)cap * sizeof *a);
        if (!a) { pthread_mutex_unlock(&S->m); free(I); return NULL; }
        S->all = a;
        S->capall = cap;
    }
    S->all[S->nall++] = I;
    pthread_mutex_unlock(&S->m);
    /* a node rendered whole already plays from its buffer: no children */
    if (n->mat_done) { I->end = n->mat_frames; return I; }
    if (n->nkid) {
        I->kid = calloc((size_t)n->nkid, sizeof *I->kid);
        if (!I->kid) return NULL;
        I->nkid = n->nkid;
        for (int k = 0; k < n->nkid; k++) {
            I->kid[k].child = instantiate(S, n->kid[k]);
            if (!I->kid[k].child) { atomic_store(&S->failed, true); continue; }
            add_reader(I->kid[k].child, &I->kid[k]);
        }
    }
    return I;
}

static void inst_free(sinst *I)
{
    if (I->started && I->n->ops->stop && !I->n->mat_done) I->n->ops->stop(I, I->st);
    free(I->st);
    for (int i = 0; i < I->nblk; i++) free(I->blk[i]);
    free(I->blk);
    free(I->kid);
    free(I->readers);
    free(I->gsnap);
    pthread_mutex_destroy(&I->m);
    pthread_cond_destroy(&I->cv);
    free(I);
}

/* Storage: block b holds frames [b * SOUT_BLOCK, (b+1) * SOUT_BLOCK). */
static float *block_for(sinst *I, int64_t b)
{
    int64_t i = b - I->base_block;
    while (i >= I->nblk) {
        if (I->nblk == I->capblk) {
            int cap = I->capblk ? I->capblk * 2 : 8;
            float **a = realloc(I->blk, (size_t)cap * sizeof *a);
            if (!a) return NULL;
            I->blk = a;
            I->capblk = cap;
        }
        float *mem = malloc(2 * SOUT_BLOCK * sizeof(float));
        if (!mem) return NULL;
        I->blk[I->nblk++] = mem;
    }
    return i >= 0 ? I->blk[i] : NULL;
}

/* Free blocks every reader is past. Called with I->m held. */
static void trim(sinst *I)
{
    if (!I->nreaders) return;
    int64_t low = INT64_MAX;
    for (int i = 0; i < I->nreaders; i++) if (I->readers[i]->cursor < low) low = I->readers[i]->cursor;
    if (low > I->pos) low = I->pos;
    int64_t first_needed = low / SOUT_BLOCK;
    int drop = (int)(first_needed - I->base_block);
    if (drop <= 0) return;
    if (drop > I->nblk) drop = I->nblk;
    for (int i = 0; i < drop; i++) free(I->blk[i]);
    memmove(I->blk, I->blk + drop, (size_t)(I->nblk - drop) * sizeof *I->blk);
    I->nblk -= drop;
    I->base_block += drop;
}

static void fail(sinst *I) { atomic_store(&I->S->failed, true); }

/* Produce frames until `upto` (or the end). */
static void produce(sinst *I, int64_t upto)
{
    pthread_mutex_lock(&I->m);
    for (;;) {
        if (I->pos >= upto || (I->end >= 0 && I->pos >= I->end) || atomic_load(&I->S->failed)) break;
        if (I->busy) { pthread_cond_wait(&I->cv, &I->m); continue; }
        I->busy = true;
        int64_t from = I->pos;
        int64_t n = upto - from;
        if (n > CHUNK) n = CHUNK;
        if (I->end >= 0 && n > I->end - from) n = I->end - from;
        int64_t room = SOUT_BLOCK - from % SOUT_BLOCK;   /* never across a storage block */
        if (n > room) n = room;
        float *mem = block_for(I, from / SOUT_BLOCK);
        pthread_mutex_unlock(&I->m);

        if (!mem) fail(I);
        else {
            float *l = mem + from % SOUT_BLOCK, *r = l + SOUT_BLOCK;
            snode *nd = I->n;
            if (nd->mat_done) {
                for (int64_t i = 0; i < n; i++) {
                    int64_t f = from + i;
                    l[i] = f < nd->mat_frames ? nd->mat_l[f] : 0.0f;
                    r[i] = f < nd->mat_frames ? nd->mat_r[f] : 0.0f;
                }
            } else {
                if (!I->started) {
                    I->started = true;
                    if (nd->ops->state_size) {
                        I->st = calloc(1, nd->ops->state_size);
                        if (!I->st) fail(I);
                    }
                    if (!atomic_load(&I->S->failed) && nd->ops->start && !nd->ops->start(I, I->st)) fail(I);
                }
                if (!atomic_load(&I->S->failed)) nd->ops->run(I, I->st, l, r, (uint32_t)n);
            }
        }

        pthread_mutex_lock(&I->m);
        I->pos = from + n;
        I->busy = false;
        pthread_cond_broadcast(&I->cv);
    }
    pthread_mutex_unlock(&I->m);
}

void sinst_kid_ensure(sinst *I, int k, int64_t upto)
{
    sinst *C = I->kid[k].child;
    if (C) produce(C, upto);
}

int64_t sinst_kid_end(sinst *I, int k)
{
    sinst *C = I->kid[k].child;
    if (!C) return 0;
    pthread_mutex_lock(&C->m);
    int64_t e = C->end;
    pthread_mutex_unlock(&C->m);
    return e;
}

/* Copy frames [from, from+n) of C (zero outside [0, min(pos, end))). */
static bool copy_out(sinst *C, int64_t from, uint32_t n, float *l, float *r)
{
    pthread_mutex_lock(&C->m);
    int64_t have = C->pos;
    if (C->end >= 0 && C->end < have) have = C->end;
    int64_t base = C->base_block * SOUT_BLOCK;
    bool zero = true;
    uint32_t i = 0;
    while (i < n) {
        int64_t f = from + i;
        if (f < 0 || f >= have || f < base) {
            /* outside what it made: silence */
            uint32_t run = 1;
            if (f < 0) { int64_t k = -f; run = (uint32_t)(k < (int64_t)(n - i) ? k : (n - i)); }
            else if (f >= have) run = n - i;
            memset(l + i, 0, run * sizeof *l);
            memset(r + i, 0, run * sizeof *r);
            i += run;
            continue;
        }
        float *mem = C->blk[f / SOUT_BLOCK - C->base_block];
        int64_t off = f % SOUT_BLOCK;
        int64_t run = SOUT_BLOCK - off;
        if (run > (int64_t)(n - i)) run = n - i;
        if (run > have - f) run = have - f;
        const float *sl = mem + off, *sr = mem + SOUT_BLOCK + off;
        for (int64_t j = 0; j < run; j++) {
            float a = sl[j], b = sr[j];
            l[i + j] = a;
            r[i + j] = b;
            if (a != 0.0f || b != 0.0f) zero = false;
        }
        i += (uint32_t)run;
    }
    pthread_mutex_unlock(&C->m);
    return zero;
}

bool sinst_read(sinst *I, int k, int64_t from, uint32_t n, float *l, float *r)
{
    sedge *e = &I->kid[k];
    sinst *C = e->child;
    if (!C) { memset(l, 0, n * sizeof *l); memset(r, 0, n * sizeof *r); return true; }
    if (from + n > 0) produce(C, from + n);
    bool zero = copy_out(C, from, n, l, r);
    if (from > e->cursor) {
        pthread_mutex_lock(&C->m);
        e->cursor = from;
        trim(C);
        pthread_mutex_unlock(&C->m);
    }
    return zero;
}

/* ------------------------------------------------------------------ */
/*  Rendering a whole node                                             */
/* ------------------------------------------------------------------ */

bool snode_materialize(snode *n)
{
    if (!n) return false;
    pthread_mutex_lock(&n->mat_lock);
    if (n->mat_done) { pthread_mutex_unlock(&n->mat_lock); return true; }
    dsp_tables_init();
    audio_fp_setup();
    ssession *S = session_new();
    sinst *root = S ? instantiate(S, n) : NULL;
    bool ok = root && !atomic_load(&S->failed);
    sedge ext = { root, 0 };
    float *L = NULL, *R = NULL;
    int64_t cap = 0, got = 0;
    if (ok) {
        add_reader(root, &ext);
        audio_in_render++;
        for (;;) {
            produce(root, got + SOUT_BLOCK);
            if (atomic_load(&S->failed)) { ok = false; break; }
            pthread_mutex_lock(&root->m);
            int64_t end = root->end, pos = root->pos;
            pthread_mutex_unlock(&root->m);
            int64_t have = end >= 0 && end < pos ? end : pos;
            if (have > got) {
                if (have > cap) {
                    int64_t nc = cap ? cap : SOUT_BLOCK;
                    while (nc < have) nc *= 2;
                    float *nl = realloc(L, (size_t)nc * sizeof *nl), *nr = nl ? realloc(R, (size_t)nc * sizeof *nr) : NULL;
                    if (nl) L = nl;
                    if (!nl || !nr) { ok = false; break; }
                    R = nr;
                    cap = nc;
                }
                copy_out(root, got, (uint32_t)(have - got), L + got, R + got);
                got = have;
                pthread_mutex_lock(&root->m);
                ext.cursor = got;
                trim(root);
                pthread_mutex_unlock(&root->m);
            }
            if (end >= 0 && got >= end) break;
        }
        audio_in_render--;
    }
    if (ok) {
        if (got == 0) {                           /* keep a valid (empty) buffer */
            L = realloc(L, sizeof *L); R = realloc(R, sizeof *R);
            if (!L || !R) ok = false;
        }
        n->mat_l = L;
        n->mat_r = R;
        n->mat_frames = (uint32_t)got;
        n->mat_done = ok;
    }
    if (!ok) { free(L); free(R); if (n->mat_l == L) { n->mat_l = n->mat_r = NULL; } }
    session_free(S);
    pthread_mutex_unlock(&n->mat_lock);
    return ok;
}

/* ------------------------------------------------------------------ */
/*  Sounds and nodes                                                   */
/* ------------------------------------------------------------------ */

snode *sound_node(sound *s)
{
    if (s->node) {
        snode *n = s->node;
        s->node = NULL;
        free(s->l); free(s->r);
        s->l = s->r = NULL;
        s->frames = 0;
        return n;
    }
    snode *n = snode_buffer(s->l, s->r, s->frames, s->length);
    s->l = s->r = NULL;
    s->frames = 0;
    return n;
}

sound sound_of_node(snode *n, sound_marks *marks)
{
    sound s = { 0 };
    s.node = n;
    s.length = n ? n->length : 0;
    s.marks = marks;
    return s;
}

sound sound_finish(sound s)
{
    if (!s.node || audio_lazy_on()) return s;
    snode *n = s.node;
    s.node = NULL;
    if (!snode_materialize(n)) { snode_unref(n); s.frames = 0; return s; }
    s.frames = n->mat_frames;
    if (atomic_load(&n->rc) == 1) {               /* ours alone: take the buffers */
        s.l = n->mat_l; s.r = n->mat_r;
        n->mat_l = n->mat_r = NULL;
        n->mat_done = false;
    } else {
        s.l = malloc((s.frames ? s.frames : 1) * sizeof(float));
        s.r = malloc((s.frames ? s.frames : 1) * sizeof(float));
        if (!s.l || !s.r) { free(s.l); free(s.r); s.l = s.r = NULL; s.frames = 0; }
        else { memcpy(s.l, n->mat_l, s.frames * sizeof(float)); memcpy(s.r, n->mat_r, s.frames * sizeof(float)); }
    }
    snode_unref(n);
    return s;
}

bool sound_materialize(sound *s)
{
    if (!s->node) return true;
    bool lazy = audio_lazy_on();
    audio_lazy(false);
    *s = sound_finish(*s);
    audio_lazy(lazy);
    return s->frames > 0 || s->length == 0;
}

bool sound_is_lazy(const sound *s) { return s->node != NULL; }

uint32_t sound_frames(const sound *s)
{
    if (!s->node) return s->frames;
    return snode_materialize(s->node) ? s->node->mat_frames : 0;
}

double audio_bpm_now(void) { return audio_voice_bpm > 0 ? audio_voice_bpm : audio.bpm; }

/* ------------------------------------------------------------------ */
/*  Buffer and silence                                                 */
/* ------------------------------------------------------------------ */

typedef struct { float *l, *r; uint32_t frames; } buf_par;

static bool buf_start(sinst *I, void *st) { (void)st; I->end = ((buf_par *)I->n->par)->frames; return true; }
static void buf_run(sinst *I, void *st, float *l, float *r, uint32_t n)
{
    (void)st;
    const buf_par *b = I->n->par;
    for (uint32_t i = 0; i < n; i++) {
        int64_t f = I->pos + i;
        l[i] = f < b->frames ? b->l[f] : 0.0f;
        r[i] = f < b->frames ? b->r[f] : 0.0f;
    }
}
static void buf_drop(snode *n) { buf_par *b = n->par; if (b) { free(b->l); free(b->r); free(b); } }
static const snode_ops buf_ops = { "buffer", 0, buf_start, buf_run, NULL, buf_drop, 0 };

snode *snode_buffer(float *l, float *r, uint32_t frames, uint32_t length)
{
    buf_par *b = calloc(1, sizeof *b);
    if (!b) { free(l); free(r); return NULL; }
    b->l = l; b->r = r; b->frames = frames;
    snode *n = snode_new(&buf_ops, b, length, 0);
    if (!n) { buf_drop(&(snode){ .par = b }); return NULL; }
    shash h;
    shash_init(&h, "buffer");
    shash_u64(&h, frames);
    if (frames) { shash_bytes(&h, l, frames * sizeof *l); shash_bytes(&h, r, frames * sizeof *r); }
    shash_done(&h, n);
    return n;
}

typedef struct { uint32_t frames; } sil_par;
static bool sil_start(sinst *I, void *st) { (void)st; I->end = ((sil_par *)I->n->par)->frames; return true; }
static void sil_run(sinst *I, void *st, float *l, float *r, uint32_t n)
{
    (void)I; (void)st;
    memset(l, 0, n * sizeof *l);
    memset(r, 0, n * sizeof *r);
}
static void free_par(snode *n) { free(n->par); }
static const snode_ops sil_ops = { "silence", 0, sil_start, sil_run, NULL, free_par, 0 };

snode *snode_silence(uint32_t frames, uint32_t length)
{
    sil_par *p = malloc(sizeof *p);
    if (!p) return NULL;
    p->frames = frames;
    snode *n = snode_new(&sil_ops, p, length, 0);
    if (!n) { free(p); return NULL; }
    shash h;
    shash_init(&h, "silence");
    shash_u64(&h, frames);
    shash_done(&h, n);
    return n;
}

/* ------------------------------------------------------------------ */
/*  Sum: parts at offsets, added in order                              */
/* ------------------------------------------------------------------ */

typedef struct { bool first_acc; uint32_t min_frames; int64_t exact; } sum_par;
typedef struct { float l[CHUNK], r[CHUNK]; } sum_state;

/* The part's frames that exist (where an eager mix would have added it):
 * [0, end) once its end is known, else everything it made so far. */
static void sum_run(sinst *I, void *vst, float *l, float *r, uint32_t n)
{
    sum_state *st = vst;
    const sum_par *p = I->n->par;
    snode *nd = I->n;
    int64_t from = I->pos;
    int k0 = 0;
    if (p->first_acc && nd->nkid > 0) {
        sinst_read(I, 0, from - nd->kid_off[0], n, l, r);
        k0 = 1;
    } else {
        memset(l, 0, n * sizeof *l);
        memset(r, 0, n * sizeof *r);
    }
    for (int k = k0; k < nd->nkid; k++) {
        int64_t off = nd->kid_off[k];
        int64_t a = from - off, b = a + n;           /* the part's frames this run covers */
        if (b <= 0) continue;                        /* hasn't started */
        int64_t e = sinst_kid_end(I, k);
        if (e >= 0 && a >= e) continue;              /* over */
        if (a < 0) a = 0;
        sinst_read(I, k, a, (uint32_t)(b - a), st->l, st->r);
        e = sinst_kid_end(I, k);
        if (e >= 0 && b > e) b = e;
        uint32_t at = (uint32_t)(a + off - from), cnt = b > a ? (uint32_t)(b - a) : 0;
        for (uint32_t i = 0; i < cnt; i++) {
            l[at + i] += st->l[i];
            r[at + i] += st->r[i];
        }
    }
    /* the end: once every part has one */
    if (p->exact >= 0) return;                       /* known from the start */
    int64_t end = p->min_frames;
    for (int k = 0; k < nd->nkid; k++) {
        int64_t e = sinst_kid_end(I, k);
        if (e < 0) return;
        if (nd->kid_off[k] + e > end) end = nd->kid_off[k] + e;
    }
    I->end = end;
}

static bool sum_start(sinst *I, void *st)
{
    (void)st;
    const sum_par *p = I->n->par;
    if (p->exact >= 0) I->end = p->exact;
    else if (I->n->nkid == 0) I->end = p->min_frames;
    return true;
}

static const snode_ops sum_ops = { "sum", sizeof(sum_state), sum_start, sum_run, NULL, free_par, 0 };

snode *snode_sum(snode **parts, const int64_t *offsets, int n, bool first_acc,
                 uint32_t min_frames, uint32_t length)
{
    return snode_sum_exact(parts, offsets, n, first_acc, min_frames, -1, length);
}

snode *snode_sum_exact(snode **parts, const int64_t *offsets, int n, bool first_acc,
                       uint32_t min_frames, int64_t exact, uint32_t length)
{
    sum_par *p = malloc(sizeof *p);
    snode *s = p ? snode_new(&sum_ops, p, length, n) : NULL;
    if (!s) { free(p); for (int i = 0; i < n; i++) snode_unref(parts[i]); return NULL; }
    p->first_acc = first_acc;
    p->min_frames = min_frames;
    p->exact = exact;
    for (int i = 0; i < n; i++) { s->kid[i] = parts[i]; s->kid_off[i] = offsets[i]; }
    shash h;
    shash_init(&h, "sum");
    shash_u64(&h, first_acc);
    shash_u64(&h, min_frames);
    shash_u64(&h, (uint64_t)exact);
    shash_done(&h, s);
    return s;
}

/* ------------------------------------------------------------------ */
/*  Scale: gain and pan                                                */
/* ------------------------------------------------------------------ */

typedef struct { float gl, gr; } scale_par;

static void scale_run(sinst *I, void *st, float *l, float *r, uint32_t n)
{
    (void)st;
    const scale_par *p = I->n->par;
    sinst_read(I, 0, I->pos, n, l, r);
    for (uint32_t i = 0; i < n; i++) { l[i] *= p->gl; r[i] *= p->gr; }
    int64_t e = sinst_kid_end(I, 0);
    if (e >= 0) I->end = e;
}

static const snode_ops scale_ops = { "scale", 0, NULL, scale_run, NULL, free_par, 0 };

snode *snode_scale(snode *in, float gl, float gr)
{
    scale_par *p = malloc(sizeof *p);
    snode *s = p ? snode_new(&scale_ops, p, in ? in->length : 0, 1) : NULL;
    if (!s) { free(p); snode_unref(in); return NULL; }
    p->gl = gl;
    p->gr = gr;
    s->kid[0] = in;
    shash h;
    shash_init(&h, "scale");
    shash_f32(&h, gl);
    shash_f32(&h, gr);
    shash_done(&h, s);
    return s;
}
