/*
 * stream.h — sounds as recipes, and the one renderer that plays them.
 *
 * A `sound` can be a recipe instead of samples: a node saying "this synth
 * playing this part", "these sounds, each starting here", "reverb on that".
 * Nothing is computed until something needs the audio. Then the renderer
 * runs the recipe block by block, from frame 0 on: as fast as it can for a
 * file (compile), or just ahead of the speakers (live). It is the same code
 * either way, so what you hear live is what gets written, sample for sample.
 *
 * Rules every node kind follows, which make that true:
 *   - A node's output depends only on its recipe: its parameters and its
 *     children's outputs. Never on the clock, the thread, which other sounds
 *     exist, or how many frames the reader asks for at a time.
 *   - A node renders its frames in order. How the frames are split into
 *     runs doesn't matter: every kind is sample-sequential, and anything
 *     that works on blocks (the limiter's peak check, a voice's notes taking
 *     turns) uses a fixed grid counted from the node's own frame 0.
 *   - Frames at or after a node's end are zero, as far as readers can tell.
 *   - Sums add their parts in the order they were placed, so the floating
 *     point result is the same however the work was scheduled.
 *
 * Because output depends only on the recipe, two nodes with the same
 * recipe (same content hash) are rendered once and read twice: a drum loop
 * played in every pass of loop() costs one render.
 *
 * Eager callers (the C API: synth_render(), fx_reverb(), ...) build the
 * node and render it at once, so there is one implementation of every DSP
 * algorithm, not an eager one and a streaming one.
 */
#pragma once

#include "audio_internal.h"
#include "voice.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

typedef struct snode snode;
typedef struct sinst sinst;

/* A node kind: how its recipe renders. */
typedef struct snode_ops {
    const char *name;
    size_t   state_size;                  /* render state, zeroed before start() */
    /* Set up a render. May set I->end when the length is known up front. */
    bool   (*start)(sinst *I, void *st);
    /* The next n frames (I->pos .. I->pos+n-1) into l, r, overwriting them.
     * Children are read with sinst_read(). Set I->end once the end is known
     * (frames past it are ignored). */
    void   (*run)(sinst *I, void *st, float *l, float *r, uint32_t n);
    void   (*stop)(sinst *I, void *st);
    void   (*drop)(snode *n);             /* free the parameters */
    /* How far past its own position an instance reads its children. */
    uint32_t lookahead;
    /* Frames before this are final (NULL: all). A stream's timeline waits
     * here for the song to add what comes next. Called with I->m held. */
    int64_t (*avail)(sinst *I);
} snode_ops;

/* Node flags */
enum {
    SNF_GLOBALS = 1,        /* runs Cm7 code that touches mutable globals: swaps a snapshot in */
    SNF_SERIAL  = 2,        /* its notes share state (globals, random numbers): one at a time, in order */
};

/* fn(ctx, i) for every i in [0, n) on this thread and the render pool;
 * returns when all have run. */
void pool_for(int n, void (*fn)(void *ctx, int i), void *ctx);

struct snode {
    const snode_ops *ops;
    atomic_int rc;
    uint64_t h[2];          /* content hash: same hash, same output */
    uint32_t length;        /* musical length, frames */
    int      flags;
    int      nkid;
    snode  **kid;
    int64_t *kid_off;       /* where each child starts, in this node's frames */
    void    *par;           /* the kind's parameters (dropped by ops->drop) */
    /* the whole output, once something rendered it all (materialize) */
    pthread_mutex_t mat_lock;
    float   *mat_l, *mat_r;
    uint32_t mat_frames;
    bool     mat_done;
};

/* Output is kept in fixed blocks, so readers never see memory move. */
#define SOUT_BLOCK 4096

typedef struct sedge {
    sinst  *child;
    int64_t cursor;         /* the lowest child frame this reader may still read */
} sedge;

struct sinst {
    snode   *n;
    struct ssession *S;
    int      nkid;
    sedge   *kid;           /* one edge per child of the node */
    int64_t  pos;           /* frames produced */
    int64_t  end;           /* total frames, or -1 until known */
    void    *st;
    bool     started;
    /* produced frames [base_block * SOUT_BLOCK, pos) */
    float  **blk;           /* blk[i]: block base_block + i, 2 * SOUT_BLOCK floats (l then r) */
    int64_t  base_block;
    int      nblk, capblk;
    int      nreaders;      /* edges reading this instance (+ external readers) */
    sedge  **readers;
    /* concurrency */
    pthread_mutex_t m;
    pthread_cond_t  cv;
    bool     busy;          /* a thread is producing it */
    bool     queued;        /* waiting in the render pool */
    int64_t  want;          /* the pool should produce up to here */
    bool     keep;          /* keep all its output (a live part that may play again) */
    bool     dropped;       /* its output was let go: it can't take new readers */
    /* Cm7 voices: a private copy of the globals they touch, and their own
     * random numbers (see stream_globals_*) */
    void    *gsnap;
    uint32_t rand_state;
};

/* ---- nodes ---------------------------------------------------------- */

snode *snode_new(const snode_ops *ops, void *par, uint32_t length, int nkid);
snode *snode_ref(snode *n);
void   snode_unref(snode *n);

/* Content hashing (128-bit). Start with the kind, feed every parameter that
 * changes the output, then the children (hash and offset). */
typedef struct { uint64_t a, b; uint64_t n; } shash;
void   shash_init(shash *h, const char *kind);
void   shash_bytes(shash *h, const void *p, size_t n);
void   shash_u64(shash *h, uint64_t v);
void   shash_f32(shash *h, float v);
void   shash_f64(shash *h, double v);
void   shash_done(shash *h, snode *n);       /* hashes the children in, sets n->h */

/* Render a whole node into buffers (cached on the node). Returns false on
 * failure (out of memory, or a Cm7 voice failed). */
bool   snode_materialize(snode *n);

/* Voices that run song code (the Cm7 runtime sets these). What a voice
 * reads from the song (its globals, the tempo, the random numbers) is kept
 * with the recipe when synth() makes it, and put in place while it renders,
 * so it plays the same whenever and wherever it renders. */
typedef struct voice_hooks {
    /* At synth() time: keep what the voice needs (NULL: nothing), hash it
     * into h, and set node flags. */
    void *(*capture)(const instrument *ins, shash *h, int *flags);
    void  (*release)(void *cap);
    /* Around each run of the node, on the rendering thread. */
    void  (*enter)(sinst *I, void *cap);
    void  (*leave)(sinst *I, void *cap);
    /* A render of the node is over (release what enter() set up in I). */
    void  (*inst_done)(sinst *I, void *cap);
    /* The song's code is about to wait for a render: let go of what it
     * holds (returns a token for resume), and take it back after. */
    int   (*yield)(void);
    void  (*resume)(int token);
    /* Notes that only read the globals they captured play at the same time:
     * the node's thread puts the globals in place around all of them (then
     * enter/leave, on each note's thread, leave the globals alone). */
    void  (*share_in)(sinst *I, void *cap);
    void  (*share_out)(sinst *I, void *cap);
} voice_hooks;
extern const voice_hooks *audio_voice_hooks;

/* ---- inside run(): reading children -------------------------------- */

/* Frames [from, from+n) of child k into l, r (zero before 0 and from its
 * end on). Returns true if every frame read is exactly zero. Tells the
 * child that frames before `from` won't be read again by this reader. */
bool   sinst_read(sinst *I, int k, int64_t from, uint32_t n, float *l, float *r);
/* The child's end, or -1 if it isn't known yet (it may need more frames). */
int64_t sinst_kid_end(sinst *I, int k);
/* Make sure child k has produced frames up to `upto` (or ended). */
void   sinst_kid_ensure(sinst *I, int k, int64_t upto);
/* The render can't go on (why: shown to the user). */
void   sinst_fail(sinst *I, const char *why);

/* ---- node kinds (audio_core.c, fx.c, synth.c, voice.c) ------------- */

/* A sound's recipe, from a sound value: lazy sounds have one already; a
 * buffer becomes a buffer node (taking the buffers). */
snode *sound_node(sound *s);
/* A sound value for a node (consumes the reference). */
sound  sound_of_node(snode *n, sound_marks *marks);

snode *snode_buffer(float *l, float *r, uint32_t frames, uint32_t length);   /* takes l, r */
snode *snode_silence(uint32_t frames, uint32_t length);
/* A sum: each part starts at its offset; added in this order. first_acc:
 * the first part starts the sum (as sound_mix's first operand does),
 * else the sum starts from zero (song timelines, repeats). The result is
 * at least min_frames long. Takes the references. */
snode *snode_sum(snode **parts, const int64_t *offsets, int n, bool first_acc,
                 uint32_t min_frames, uint32_t length);
/* The same, exactly `exact` frames long (cut or padded), when exact >= 0. */
snode *snode_sum_exact(snode **parts, const int64_t *offsets, int n, bool first_acc,
                       uint32_t min_frames, int64_t exact, uint32_t length);
snode *snode_scale(snode *in, float gl, float gr);                           /* takes in */

/* Eager callers: build, then render. */
bool   audio_lazy_on(void);
sound  sound_finish(sound s);         /* in eager mode: render it now */

/* Shared one-time initialisation of DSP tables (thread-safe). */
void   dsp_tables_init(void);

/* Cm7 voices running on render threads (voice.c / the runtime) */
extern __thread double audio_voice_bpm;     /* tempo inside a voice: the song's when synth() was called */
extern __thread int    audio_in_render;     /* > 0: this thread is rendering (song functions refuse) */
