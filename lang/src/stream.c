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
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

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
    char     err[600];                        /* the first failure's reason */
    bool     parallel;                        /* children render ahead on the pool */
    atomic_int inflight;                      /* pool tasks of this session not finished */
    const volatile int *cancel;               /* set (non-zero) by the caller: stop, it isn't wanted */
} ssession;

/* ------------------------------------------------------------------ */
/*  The render pool: while an instance renders a run, its children     */
/*  render their next frames on other cores. Readers that get there    */
/*  first wait for them; the numbers are the same either way.          */
/* ------------------------------------------------------------------ */

#define AHEAD 8192                            /* frames a child may render ahead of its reader */

__thread int audio_serial;                    /* > 0: render on this thread only */
static __thread bool in_pool;                 /* a pool thread: never waits for a stream to grow */
static __thread char last_error[600];         /* why the last render on this thread failed */

/* fork-join work (pool_for): helpers take indexes until none are left */
typedef struct pbatch {
    atomic_int next, done, refs;
    int n;
    void (*fn)(void *ctx, int i);
    void *ctx;
    pthread_mutex_t m;
    pthread_cond_t cv;
} pbatch;

typedef struct ptask { sinst *I; pbatch *b; struct ptask *next; } ptask;

static void batch_work(pbatch *b)
{
    for (;;) {
        int i = atomic_fetch_add(&b->next, 1);
        if (i >= b->n) break;
        b->fn(b->ctx, i);
        if (atomic_fetch_add(&b->done, 1) + 1 == b->n) {
            pthread_mutex_lock(&b->m);
            pthread_cond_broadcast(&b->cv);
            pthread_mutex_unlock(&b->m);
        }
    }
}

static void batch_unref(pbatch *b)
{
    if (atomic_fetch_sub(&b->refs, 1) != 1) return;
    pthread_mutex_destroy(&b->m);
    pthread_cond_destroy(&b->cv);
    free(b);
}

static struct {
    pthread_mutex_t m;
    pthread_cond_t  cv;
    pthread_cond_t  help;                     /* readers waiting on a busy instance: work came, or a run ended */
    ptask *head, *tail;
    int    threads;                           /* made so far (they stay, asleep when not allowed) */
    int    active;                            /* how many of them may work now */
    int    base;                              /* ... normally (render threads - 1: the reader works too) */
    int    max;                               /* ... at most: the machine's threads - 1 */
} pool = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, NULL, NULL, 0, 0, 0, 0 };

static void produce(sinst *I, int64_t upto);

/* Rendering yields to the rest of the program (an editor drawing its
 * playhead): it is always ahead of what is heard, so it can wait a little. */
void audio_render_thread_priority(void)
{
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 5);
}

static void *pool_main(void *arg)
{
    int index = (int)(intptr_t)arg;
    audio_render_thread_priority();
    audio_fp_setup();
    audio_in_render = 1;
    in_pool = true;
    for (;;) {
        pthread_mutex_lock(&pool.m);
        /* beyond `active`: asleep, no CPU, until a burst wants it again */
        while (!pool.head || index >= pool.active) pthread_cond_wait(&pool.cv, &pool.m);
        ptask *t = pool.head;
        pool.head = t->next;
        if (!pool.head) pool.tail = NULL;
        pthread_mutex_unlock(&pool.m);
        if (t->b) {                                  /* helping with a pool_for */
            batch_work(t->b);
            batch_unref(t->b);
            free(t);
            continue;
        }
        sinst *I = t->I;
        free(t);
        pthread_mutex_lock(&I->m);
        int64_t want = I->want;
        I->queued = false;
        pthread_mutex_unlock(&I->m);
        if (!atomic_load(&I->S->failed)) produce(I, want);
        atomic_fetch_sub(&I->S->inflight, 1);
    }
    return NULL;
}

/* Threads that render, counting the one that asks for the sound: every
 * core the machine has, by default (0). They run at a lower priority than
 * the rest of the program (audio_render_thread_priority), so an editor
 * drawing, or anything else running, still comes first: a heavy song takes
 * what is free, not what is needed elsewhere. Set before the first render
 * (cm7 --threads, CM7_THREADS) to use fewer. */
static int render_threads = 0;

void audio_set_render_threads(int n)
{
    if (n > 0) render_threads = n > 64 ? 64 : n;
}

/* pool.m held: make threads until `want` exist */
static void pool_grow(int want)
{
    while (pool.threads < want) {
        pthread_t th;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 16u << 20);      /* voices can nest calls deeply */
        bool ok = pthread_create(&th, &a, pool_main, (void *)(intptr_t)pool.threads) == 0;
        pthread_attr_destroy(&a);
        if (!ok) break;
        pthread_detach(th);
        pool.threads++;
    }
    if (pool.active > pool.threads) pool.active = pool.threads;
}

static pthread_once_t pool_once = PTHREAD_ONCE_INIT;
static void pool_start(void)
{
    long n = render_threads;
    const char *env = getenv("CM7_THREADS");
    if (env && atoi(env) > 0) n = atoi(env) > 64 ? 64 : atoi(env);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (cpus < 1) cpus = 1;
    if (cpus > 64) cpus = 64;
    if (n <= 0) n = cpus;
    pool.base = (int)n - 1;                          /* the reader's thread works too */
    pool.max = (int)cpus - 1 > pool.base ? (int)cpus - 1 : pool.base;
    pthread_mutex_lock(&pool.m);
    pool.active = pool.base;
    pool_grow(pool.base);
    pthread_mutex_unlock(&pool.m);
}

/* For a while, render on `threads` threads (counting the reader), between
 * the usual number and every thread the machine has; 0: back to usual.
 * Live play does this when it is short of sound ahead: a heavy start gets
 * every core, and gives them back as it gets ahead. The sound is the same
 * whatever the number. */
void audio_render_burst(int threads)
{
    pthread_once(&pool_once, pool_start);
    int want = threads <= 0 ? pool.base : threads - 1;
    if (want < pool.base) want = pool.base;
    if (want > pool.max) want = pool.max;
    /* once there are workers, keep one: renders that started with them
     * queued work for them, and wait for it */
    if (want < 1 && pool.threads > 0) want = 1;
    pthread_mutex_lock(&pool.m);
    if (want != pool.active) {
        pool_grow(want);
        pool.active = want < pool.threads ? want : pool.threads;
        pthread_cond_broadcast(&pool.cv);              /* woken ones find work; the rest sleep again */
    }
    pthread_mutex_unlock(&pool.m);
}

int audio_render_threads_now(void)
{
    pthread_once(&pool_once, pool_start);
    return pool.active + 1;
}

/* Renders this thread starts stop when *flag becomes non-zero (NULL: never). */
static __thread const volatile int *tl_cancel;
void audio_set_cancel(const volatile int *flag) { tl_cancel = flag; }

/* Ask the pool to render I up to `upto` (if it isn't there yet). */
static void prefetch(sinst *I, int64_t upto)
{
    pthread_mutex_lock(&I->m);
    bool go = I->pos < upto && !(I->end >= 0 && I->pos >= I->end) && upto > I->want;
    if (go) I->want = upto;
    bool post = go && !I->queued && !I->busy;
    if (post) I->queued = true;
    pthread_mutex_unlock(&I->m);
    if (!post) return;
    ptask *t = malloc(sizeof *t);
    if (!t) { pthread_mutex_lock(&I->m); I->queued = false; pthread_mutex_unlock(&I->m); return; }
    t->I = I;
    t->b = NULL;
    t->next = NULL;
    atomic_fetch_add(&I->S->inflight, 1);
    pthread_mutex_lock(&pool.m);
    if (pool.tail) pool.tail->next = t; else pool.head = t;
    pool.tail = t;
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.m);
}

/* fn(ctx, i) for every i in [0, n), on this thread and the pool; returns
 * when all have run. The calling thread works too, so it never waits for
 * a pool that is busy elsewhere. */
void pool_for(int n, void (*fn)(void *ctx, int i), void *ctx)
{
    pthread_once(&pool_once, pool_start);
    int act = pool.active;
    if (n <= 1 || act == 0) { for (int i = 0; i < n; i++) fn(ctx, i); return; }
    pbatch *b = calloc(1, sizeof *b);
    if (!b) { for (int i = 0; i < n; i++) fn(ctx, i); return; }
    b->n = n;
    b->fn = fn;
    b->ctx = ctx;
    pthread_mutex_init(&b->m, NULL);
    pthread_cond_init(&b->cv, NULL);
    int helpers = n - 1 < act ? n - 1 : act;
    atomic_init(&b->refs, 1 + helpers);
    pthread_mutex_lock(&pool.m);
    for (int h = 0; h < helpers; h++) {              /* at the front: someone is waiting on these */
        ptask *t = calloc(1, sizeof *t);
        if (!t) { atomic_fetch_sub(&b->refs, 1); continue; }
        t->b = b;
        t->next = pool.head;
        pool.head = t;
        if (!pool.tail) pool.tail = t;
    }
    pthread_cond_broadcast(&pool.cv);
    pthread_cond_broadcast(&pool.help);
    pthread_mutex_unlock(&pool.m);
    batch_work(b);
    pthread_mutex_lock(&b->m);
    while (atomic_load(&b->done) < n) pthread_cond_wait(&b->cv, &b->m);
    pthread_mutex_unlock(&b->m);
    batch_unref(b);
}

static ssession *session_new(void)
{
    ssession *S = calloc(1, sizeof *S);
    if (!S) return NULL;
    pthread_mutex_init(&S->m, NULL);
    S->cap = 64;
    S->tab = calloc((size_t)S->cap, sizeof *S->tab);
    if (!S->tab) { free(S); return NULL; }
    pthread_once(&pool_once, pool_start);
    S->parallel = pool.active > 0 && audio_serial == 0;
    S->cancel = tl_cancel;
    return S;
}

static void inst_free(sinst *I);

static void session_free(ssession *S)
{
    if (!S) return;
    atomic_store(&S->failed, true);               /* queued work for it stops at once */
    while (atomic_load(&S->inflight) > 0) sched_yield();
    for (int i = S->nall; i-- > 0;) inst_free(S->all[i]);
    free(S->all);
    free(S->tab);
    pthread_mutex_destroy(&S->m);
    free(S);
}

void sinst_fail(sinst *I, const char *why)
{
    ssession *S = I->S;
    pthread_mutex_lock(&S->m);
    if (!S->err[0] && why) snprintf(S->err, sizeof S->err, "%s", why);
    pthread_mutex_unlock(&S->m);
    atomic_store(&S->failed, true);
}

static bool same_hash(const snode *a, const snode *b) { return a->h[0] == b->h[0] && a->h[1] == b->h[1]; }

static sinst *inst_new(ssession *S, snode *n);

static sinst *table_find(ssession *S, const snode *n)
{
    uint32_t mask = (uint32_t)S->cap - 1, i = (uint32_t)n->h[0] & mask;
    while (S->tab[i]) {
        if (same_hash(S->tab[i]->n, n)) return S->tab[i];
        i = (i + 1) & mask;
    }
    return NULL;
}

static void reader_add(sinst *C, sedge *e)      /* with C->m held */
{
    if (C->nreaders % 8 == 0) {
        sedge **r = realloc(C->readers, (size_t)(C->nreaders + 8) * sizeof *r);
        if (!r) return;
        C->readers = r;
    }
    e->child = C;
    e->cursor = 0;
    C->readers[C->nreaders++] = e;
}

static void table_put(ssession *S, sinst *I);

/* A reader (from frame 0) for node n: the session's instance of the same
 * recipe if it still has frame 0, else a new one. One render per distinct
 * recipe, so a sound used twice is computed once. */
static sinst *attach(ssession *S, snode *n, sedge *e)
{
    pthread_mutex_lock(&S->m);
    sinst *I = table_find(S, n);
    pthread_mutex_unlock(&S->m);
    if (I) {
        pthread_mutex_lock(&I->m);
        bool ok = I->base_block == 0 && !I->dropped;
        if (ok) reader_add(I, e);
        pthread_mutex_unlock(&I->m);
        if (ok) return I;
    }
    I = inst_new(S, n);                          /* makes the children's instances first */
    if (!I) return NULL;
    pthread_mutex_lock(&I->m);
    reader_add(I, e);
    pthread_mutex_unlock(&I->m);
    table_put(S, I);
    return I;
}

/* The table's instance for I's recipe becomes I. */
static void table_put(ssession *S, sinst *I)
{
    snode *n = I->n;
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
    uint32_t mask = (uint32_t)S->cap - 1, i = (uint32_t)n->h[0] & mask;
    while (S->tab[i] && !same_hash(S->tab[i]->n, n)) i = (i + 1) & mask;
    if (!S->tab[i]) S->count++;
    S->tab[i] = I;                               /* (a replaced one lives on in `all`) */
    pthread_mutex_unlock(&S->m);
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
        for (int k = 0; k < n->nkid; k++)
            if (!attach(S, n->kid[k], &I->kid[k])) atomic_store(&S->failed, true);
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
    if (!I->nreaders || I->keep) return;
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

/* A reader found I being rendered by someone else (I->m held). Rather than
 * sleep, it takes a share of any pool_for that is waiting for hands (often
 * that very render's notes), else sleeps until there is some or a run
 * ends. Returns with I->m held again; the caller looks at I afresh. */
static void help_while_busy(sinst *I)
{
    pthread_mutex_lock(&pool.m);              /* before letting go of I: its end can't be missed */
    pthread_mutex_unlock(&I->m);
    ptask *t = pool.head;
    if (t && t->b) {
        pool.head = t->next;
        if (!pool.head) pool.tail = NULL;
        pthread_mutex_unlock(&pool.m);
        batch_work(t->b);
        batch_unref(t->b);
        free(t);
    } else {
        pthread_cond_wait(&pool.help, &pool.m);
        pthread_mutex_unlock(&pool.m);
    }
    pthread_mutex_lock(&I->m);
}

/* Produce frames until `upto` (or the end). */
static void produce(sinst *I, int64_t upto)
{
    pthread_mutex_lock(&I->m);
    for (;;) {
        if (I->pos >= upto || (I->end >= 0 && I->pos >= I->end) || atomic_load(&I->S->failed)) break;
        if (I->S->cancel && *I->S->cancel) {          /* not wanted any more */
            pthread_mutex_unlock(&I->m);
            sinst_fail(I, "cancelled");
            pthread_mutex_lock(&I->m);
            break;
        }
        if (I->busy) {                               /* pool threads too: a note job never waits */
            help_while_busy(I);
            continue;
        }
        /* a stream's timeline: only frames nothing more can be added to */
        int64_t lim = I->n->ops->avail && !I->n->mat_done ? I->n->ops->avail(I) : INT64_MAX;
        if (I->pos >= lim) {
            if (in_pool) break;                      /* prefetch: come back later */
            pthread_cond_wait(&I->cv, &I->m);
            continue;
        }
        I->busy = true;
        int64_t from = I->pos;
        int64_t n = upto - from;
        if (n > CHUNK) n = CHUNK;
        if (n > lim - from) n = lim - from;
        if (I->end >= 0 && n > I->end - from) n = I->end - from;
        int64_t room = SOUT_BLOCK - from % SOUT_BLOCK;   /* never across a storage block */
        if (n > room) n = room;
        float *mem = block_for(I, from / SOUT_BLOCK);
        pthread_mutex_unlock(&I->m);

        /* the children's next frames, on other cores, while this run goes */
        if (I->S->parallel && !I->n->mat_done)
            for (int k = 0; k < I->nkid; k++)
                if (I->kid[k].child)
                    prefetch(I->kid[k].child, from + n + AHEAD + I->n->ops->lookahead - I->n->kid_off[k]);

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
        pthread_mutex_lock(&pool.m);              /* readers helping elsewhere: look again */
        pthread_cond_broadcast(&pool.help);
        pthread_mutex_unlock(&pool.m);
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

static bool edge_read(sedge *e, int64_t from, uint32_t n, float *l, float *r);

bool sinst_read(sinst *I, int k, int64_t from, uint32_t n, float *l, float *r)
{
    return edge_read(&I->kid[k], from, n, l, r);
}

static int64_t edge_end(sedge *e)
{
    sinst *C = e->child;
    if (!C) return 0;
    pthread_mutex_lock(&C->m);
    int64_t end = C->end;
    pthread_mutex_unlock(&C->m);
    return end;
}

static bool edge_read(sedge *e, int64_t from, uint32_t n, float *l, float *r)
{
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
    /* the song's code waits here: it lets go of the globals meanwhile */
    int token = audio_voice_hooks && audio_voice_hooks->yield ? audio_voice_hooks->yield() : 0;
    ssession *S = session_new();
    sedge ext = { 0 };
    sinst *root = S ? attach(S, n, &ext) : NULL;
    bool ok = root && !atomic_load(&S->failed);
    float *L = NULL, *R = NULL;
    int64_t cap = 0, got = 0;
    if (ok) {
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
    if (!ok) {
        free(L); free(R);
        if (n->mat_l == L) { n->mat_l = n->mat_r = NULL; }
        snprintf(last_error, sizeof last_error, "%s", S && S->err[0] ? S->err : "out of memory");
    }
    if (getenv("CM7_STREAM_DEBUG")) {
        int ninst = S ? S->nall : 0, nglob = 0;
        for (int i = 0; i < ninst; i++) if (S->all[i]->n->flags & SNF_GLOBALS) nglob++;
        fprintf(stderr, "render %-12s %8.2f s audio  %4d instances (%d with globals)  parallel %d\n", n->ops->name,
                got / (double)audio.rate, ninst, nglob, S ? S->parallel : 0);
    }
    session_free(S);
    if (audio_voice_hooks && audio_voice_hooks->resume) audio_voice_hooks->resume(token);
    pthread_mutex_unlock(&n->mat_lock);
    return ok;
}

const char *audio_render_error(void) { return last_error; }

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
static const snode_ops buf_ops = { "buffer", 0, buf_start, buf_run, NULL, buf_drop, 0, NULL };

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
static const snode_ops sil_ops = { "silence", 0, sil_start, sil_run, NULL, free_par, 0, NULL };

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

static const snode_ops sum_ops = { "sum", sizeof(sum_state), sum_start, sum_run, NULL, free_par, 0, NULL };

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

static const snode_ops scale_ops = { "scale", 0, NULL, scale_run, NULL, free_par, 0, NULL };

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

/* ------------------------------------------------------------------ */
/*  Streams: a timeline that grows while it plays, then the master     */
/* ------------------------------------------------------------------ */

/*
 * The timeline is a sum from zero of its parts, added in order at their
 * frames: the same arithmetic as a song's sum, so a song streamed part by
 * part gives the same samples as the song rendered whole. Parts can be
 * added while it renders, but never before its horizon: frames before the
 * horizon are final, and that is as far as it renders until the song says
 * more (commit) or that it is done (close).
 */
typedef struct { snode *n; int64_t at; } tl_part;

typedef struct {
    pthread_mutex_t m;
    tl_part *part;
    int      n, cap;
    int64_t  horizon;
    bool     closed;
    bool     keep;            /* keep parts whole: a part added again replays */
    sinst   *inst;
} tl_par;

typedef struct {
    sedge  **e;               /* a reader per part taken so far */
    int64_t *at;
    int      ne, cap;
    sinst  **kept;            /* parts kept whole (keep), oldest first */
    int      nkept, capkept;
    float    tl[CHUNK], tr[CHUNK];
} tl_st;

/* Kept parts let a part played again replay; past this many frames of
 * them, the oldest are let go (about 10 minutes of audio, 230 MB). */
#define KEEP_FRAMES ((int64_t)48000 * 600)

static void tl_keep(tl_st *st, sinst *C)
{
    for (int i = 0; i < st->nkept; i++) if (st->kept[i] == C) return;   /* reused: kept already */
    if (st->nkept == st->capkept) {
        int cap = st->capkept ? st->capkept * 2 : 16;
        sinst **k = realloc(st->kept, (size_t)cap * sizeof *k);
        if (!k) return;
        st->kept = k;
        st->capkept = cap;
    }
    st->kept[st->nkept++] = C;
    int64_t total = 0;
    for (int i = 0; i < st->nkept; i++) total += st->kept[i]->pos;
    while (st->nkept > 1 && total > KEEP_FRAMES) {
        sinst *old = st->kept[0];
        memmove(st->kept, st->kept + 1, (size_t)(st->nkept - 1) * sizeof *st->kept);
        st->nkept--;
        pthread_mutex_lock(&old->m);
        total -= old->pos;
        old->keep = false;
        trim(old);                                /* what its readers are past goes now */
        pthread_mutex_unlock(&old->m);
    }
}

static int64_t tl_avail(sinst *I)
{
    tl_par *p = I->n->par;
    pthread_mutex_lock(&p->m);
    int64_t h = p->closed ? INT64_MAX : p->horizon;
    pthread_mutex_unlock(&p->m);
    return h;
}

static bool tl_start(sinst *I, void *st)
{
    (void)st;
    tl_par *p = I->n->par;
    pthread_mutex_lock(&p->m);
    p->inst = I;
    pthread_mutex_unlock(&p->m);
    return true;
}

/* parts added since the last run: readers for them */
static void tl_take(sinst *I, tl_st *st)
{
    tl_par *p = I->n->par;
    pthread_mutex_lock(&p->m);
    int total = p->n;
    for (int k = st->ne; k < total; k++) {
        if (st->ne == st->cap) {
            int cap = st->cap ? st->cap * 2 : 16;
            sedge **e = realloc(st->e, (size_t)cap * sizeof *e);
            int64_t *at = e ? realloc(st->at, (size_t)cap * sizeof *at) : NULL;
            if (e) st->e = e;
            if (!e || !at) { fail(I); break; }
            st->at = at;
            st->cap = cap;
        }
        sedge *e = calloc(1, sizeof *e);
        if (!e) { fail(I); break; }
        st->e[st->ne] = e;
        st->at[st->ne] = p->part[k].at;
        st->ne++;
        sinst *C = attach(I->S, p->part[k].n, e);
        if (!C) { fail(I); break; }
        if (p->keep) {
            pthread_mutex_lock(&C->m);
            C->keep = true;
            pthread_mutex_unlock(&C->m);
            tl_keep(st, C);
        }
    }
    pthread_mutex_unlock(&p->m);
}

static void tl_run(sinst *I, void *vst, float *l, float *r, uint32_t n)
{
    tl_st *st = vst;
    tl_par *p = I->n->par;
    tl_take(I, st);
    const int64_t from = I->pos;
    if (I->S->parallel)
        for (int k = 0; k < st->ne; k++)
            if (st->e[k]->child) prefetch(st->e[k]->child, from + n + AHEAD - st->at[k]);
    memset(l, 0, n * sizeof *l);
    memset(r, 0, n * sizeof *r);
    for (int k = 0; k < st->ne; k++) {
        int64_t off = st->at[k];
        int64_t a = from - off, b = a + n;
        if (b <= 0) continue;
        int64_t e = edge_end(st->e[k]);
        if (e >= 0 && a >= e) continue;
        if (a < 0) a = 0;
        edge_read(st->e[k], a, (uint32_t)(b - a), st->tl, st->tr);
        e = edge_end(st->e[k]);
        if (e >= 0 && b > e) b = e;
        uint32_t at = (uint32_t)(a + off - from), cnt = b > a ? (uint32_t)(b - a) : 0;
        for (uint32_t i = 0; i < cnt; i++) {
            l[at + i] += st->tl[i];
            r[at + i] += st->tr[i];
        }
    }
    /* the end: closed, and every part has one */
    pthread_mutex_lock(&p->m);
    bool closed = p->closed && st->ne == p->n;
    pthread_mutex_unlock(&p->m);
    if (!closed) return;
    int64_t end = 0;
    for (int k = 0; k < st->ne; k++) {
        int64_t e = edge_end(st->e[k]);
        if (e < 0) return;
        if (st->at[k] + e > end) end = st->at[k] + e;
    }
    I->end = end;
}

static void tl_stop(sinst *I, void *vst)
{
    (void)I;
    tl_st *st = vst;
    for (int k = 0; k < st->ne; k++) free(st->e[k]);
    free(st->e);
    free(st->at);
    free(st->kept);
}

static void tl_drop(snode *n)
{
    tl_par *p = n->par;
    if (!p) return;
    for (int k = 0; k < p->n; k++) snode_unref(p->part[k].n);
    free(p->part);
    pthread_mutex_destroy(&p->m);
    free(p);
}

static const snode_ops tl_ops = { "timeline", sizeof(tl_st), tl_start, tl_run, tl_stop, tl_drop, 0, tl_avail };

snode *snode_limit(snode *in, float ceiling_db);   /* fx.c */

struct audio_stream {
    ssession *S;
    snode    *tl;             /* the timeline */
    snode    *root;           /* limiter(timeline), or the timeline */
    sinst    *ri;
    sedge     ext;
    int64_t   got;
    char      err[600];
};

audio_stream *audio_stream_new(bool master)
{
    dsp_tables_init();
    audio_stream *st = calloc(1, sizeof *st);
    tl_par *p = st ? calloc(1, sizeof *p) : NULL;
    if (!p) { free(st); return NULL; }
    pthread_mutex_init(&p->m, NULL);
    st->tl = snode_new(&tl_ops, p, 0, 0);
    if (!st->tl) { free(p); free(st); return NULL; }
    shash h;
    shash_init(&h, "timeline");
    shash_u64(&h, (uint64_t)(uintptr_t)st);      /* its own: never shared */
    shash_done(&h, st->tl);
    st->root = master ? snode_limit(snode_ref(st->tl), -1.0f) : snode_ref(st->tl);
    st->S = st->root ? session_new() : NULL;
    st->ri = st->S ? attach(st->S, st->root, &st->ext) : NULL;
    if (!st->ri) { audio_stream_free(st); return NULL; }
    return st;
}

static void tl_wake(audio_stream *st)
{
    tl_par *p = st->tl->par;
    pthread_mutex_lock(&p->m);
    sinst *I = p->inst;
    pthread_mutex_unlock(&p->m);
    if (!I) return;
    pthread_mutex_lock(&I->m);
    pthread_cond_broadcast(&I->cv);
    pthread_mutex_unlock(&I->m);
}

bool audio_stream_add(audio_stream *st, sound s, int64_t at)
{
    tl_par *p = st->tl->par;
    if (!s.node && !s.frames) { sound_free(&s); return true; }    /* nothing to hear */
    snode *n = sound_node(&s);
    sound_free(&s);
    if (!n) return false;
    pthread_mutex_lock(&p->m);
    bool ok = !p->closed && at >= p->horizon;
    if (ok && p->n == p->cap) {
        int cap = p->cap ? p->cap * 2 : 16;
        tl_part *part = realloc(p->part, (size_t)cap * sizeof *part);
        if (part) { p->part = part; p->cap = cap; } else ok = false;
    }
    if (ok) p->part[p->n++] = (tl_part){ n, at };
    pthread_mutex_unlock(&p->m);
    if (!ok) snode_unref(n);
    return ok;
}

void audio_stream_commit(audio_stream *st, int64_t upto)
{
    tl_par *p = st->tl->par;
    pthread_mutex_lock(&p->m);
    if (upto > p->horizon) p->horizon = upto;
    pthread_mutex_unlock(&p->m);
    tl_wake(st);
}

void audio_stream_close(audio_stream *st)
{
    tl_par *p = st->tl->par;
    pthread_mutex_lock(&p->m);
    p->closed = true;
    pthread_mutex_unlock(&p->m);
    tl_wake(st);
}

void audio_stream_cache(audio_stream *st, bool keep_parts)
{
    tl_par *p = st->tl->par;
    pthread_mutex_lock(&p->m);
    p->keep = keep_parts;
    pthread_mutex_unlock(&p->m);
}

uint32_t audio_stream_read(audio_stream *st, float *l, float *r, uint32_t frames)
{
    if (!st->ri || atomic_load(&st->S->failed)) return 0;
    audio_fp_setup();
    audio_in_render++;
    uint32_t done = 0;
    while (done < frames) {
        uint32_t n = frames - done;
        produce(st->ri, st->got + n);
        if (atomic_load(&st->S->failed)) break;
        pthread_mutex_lock(&st->ri->m);
        int64_t end = st->ri->end, pos = st->ri->pos;
        pthread_mutex_unlock(&st->ri->m);
        int64_t have = end >= 0 && end < pos ? end : pos;
        if (have <= st->got) break;                    /* ended */
        uint32_t k = have - st->got < n ? (uint32_t)(have - st->got) : n;
        copy_out(st->ri, st->got, k, l + done, r + done);
        st->got += k;
        done += k;
        pthread_mutex_lock(&st->ri->m);
        st->ext.cursor = st->got;
        trim(st->ri);
        pthread_mutex_unlock(&st->ri->m);
    }
    audio_in_render--;
    if (atomic_load(&st->S->failed) && !st->err[0])
        snprintf(st->err, sizeof st->err, "%s", st->S->err[0] ? st->S->err : "the song couldn't be rendered");
    return done;
}

int64_t audio_stream_position(const audio_stream *st) { return st->got; }

int64_t audio_stream_end(audio_stream *st)
{
    if (!st->ri) return 0;
    pthread_mutex_lock(&st->ri->m);
    int64_t e = st->ri->end;
    pthread_mutex_unlock(&st->ri->m);
    return e;
}

const char *audio_stream_error(const audio_stream *st) { return st->err[0] ? st->err : NULL; }

void audio_stream_free(audio_stream *st)
{
    if (!st) return;
    if (st->tl) audio_stream_close(st);
    session_free(st->S);
    snode_unref(st->root);
    snode_unref(st->tl);
    free(st);
}
